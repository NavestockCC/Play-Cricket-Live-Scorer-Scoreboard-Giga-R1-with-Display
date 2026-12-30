// Play-Cricket app simulator, for an Arduino UNO WiFi Rev2.
//
// Connects to the scoreboard ("PlayCricketScorer") over Bluetooth LE and
// sends what the Play-Cricket Scorer app sends in its "Generic" scoreboard
// modes, so the scoreboard can be tested without a phone: one
// <3-letter code><value> message per write, each waiting for the
// scoreboard's reply before the next, as the app does.
//
// It plays a pretend second innings -- a chase of 150 in 20 overs -- one
// ball at a time, from Serial Monitor commands (115200 baud; type a
// command and press Enter, ? lists them). Like the app, it sends the
// whole match state 1.5 s after every (re)connect, then a batch of
// changes after each ball. Balls played while disconnected are caught up
// by that full state, as with the app.
//
// The codes, and the order the app sends them in, come from captures of
// the real app on the scoreboard's debug build. Formats of values the
// scoreboard doesn't show (bowling figures, last wicket, run rates) are
// best guesses.
//
// The scoreboard takes one connection at a time: disconnect the phone
// first.

#include <Arduino.h>
#include <ArduinoBLE.h>
#include <stdarg.h>
// For the link's packet size, which ArduinoBLE's public API doesn't cover.
#include <utility/ATT.h>
#include <utility/HCI.h>

const char SERVICE_UUID[] = "5a0d6a15-b664-4304-8530-3a0ec53e5bc1";
const char CHAR_UUID[]    = "df531f62-fc0b-40ce-81b2-32a6262ea440";

// Packet size (ATT MTU) asked for on connect. On AVR boards ArduinoBLE
// leaves it at Bluetooth's minimum, 23, which cuts every write to 20
// bytes (names to 17 letters). 64 allows 61-byte writes -- more than the
// 46 characters the scoreboard keeps -- yet stays small for this board's
// 6 KB of RAM (ArduinoBLE puts buffers this size on the stack).
const uint16_t WANTED_MTU = 64;
const uint16_t MIN_MTU = 23;   // Bluetooth's minimum
const int WRITE_OVERHEAD = 3;  // bytes of a packet a write's header takes

// Longest message sent, incl. '\0'.
const int MAX_MESSAGE = WANTED_MTU - WRITE_OVERHEAD + 1;

// Like the app: the full state this long after connecting.
const unsigned long FULL_STATE_DELAY_MS = 1500;
// Between balls when it plays by itself ('a').
const unsigned long AUTO_BALL_INTERVAL_MS = 3000;
// Between the steps of the name test ('t'), to see each on the screen.
const unsigned long NAME_TEST_STEP_MS = 2500;

/* -------------------------------------------------------------
 * THE PRETEND MATCH
 * ------------------------------------------------------------- */
const char BATTING_TEAM[]  = "Lower Wickham CC";
const char FIELDING_TEAM[] = "Upper Stumpton CC";

const int OVERS = 20;
const int FIRST_INNINGS_RUNS = 149;    // the fielding team's total
const int FIRST_INNINGS_WICKETS = 7;
const int TARGET = FIRST_INNINGS_RUNS + 1;

// Batting order. No. 5's name is longer than the 43 characters the
// scoreboard keeps, to see it cut, wrapped and ended with "...".
const char* const BATTERS[11] = {
  "Tom Smith", "Will Jones", "Lewis Brown", "Dan Patel",
  "Alexander Montgomery-Fitzwilliam the Third, Esq.",
  "Sam O'Neill", "Raj Krishnamurthy", "Oliver Wright", "Jack Turner",
  "George Hall", "Ali Khan",
};

// Fielding side: the first two bowl alternate overs, the last keeps wicket.
const char* const FIELDERS[11] = {
  "Mark Evans", "Rob Hughes", "Pete Morgan", "Simon Lee", "Gary Price",
  "Neil Cooper", "Ian Bell-Ward", "Phil Owen", "Kev Marsh", "Andy Pope",
  "Steve Dyer",
};
const int8_t WICKET_KEEPER = 10;

const int8_t NOBODY = -1;
const int WICKET = -1; // playBall()'s 'runs' for a ball that takes a wicket

struct Batter {
  int8_t player; // index in BATTERS, or NOBODY
  int runs;
  int balls;
};

struct Bowler {
  int8_t player; // index in FIELDERS
  int runs;
  int wickets;
};

struct Match {
  int runs, wickets;
  int balls;          // legal balls bowled
  Batter bat[2];      // slot 0 is the app's "B1", slot 1 "B2"
  uint8_t striker;    // slot on strike
  int8_t nextBatter;  // index in BATTERS
  Bowler bowl[2];     // slot 0 is "F1", slot 1 "F2"
  uint8_t bowling;    // slot bowling this over
  char over[20];      // this over so far, e.g. "1 0 4 W "
  bool finished;

  // Last wicket
  bool anyWicket;
  int lwScore;        // team score when it fell
  int8_t lwPlayer;
  int lwRuns, lwBalls;
  const char* lwHow;
  int8_t lwBowler;    // index in FIELDERS, or NOBODY (run out)
  int8_t lwFielder;   // index in FIELDERS, or NOBODY
};

static Match m;

/* -------------------------------------------------------------
 * CONNECTION
 * ------------------------------------------------------------- */
static BLEDevice scoreboard;
static BLECharacteristic scoreChar;
static bool linked = false;   // connected, and the characteristic found
static bool scanning = false;
static int maxWrite = MIN_MTU - WRITE_OVERHEAD;
static unsigned long fullStateDueAt = 0; // 0: none due

static bool autoPlay = false;
static unsigned long lastAutoBall = 0;

// Prints bytes in quotes, anything that isn't printable ASCII as \xNN,
// so padding (spaces, CR, LF, NUL) shows.
static void printEscaped(const char* data, int length) {
  Serial.print('"');
  for (int i = 0; i < length; i++) {
    uint8_t c = (uint8_t)data[i];
    if (c >= ' ' && c <= '~') {
      Serial.print((char)c);
    } else {
      Serial.print(F("\\x"));
      if (c < 0x10) Serial.print('0');
      Serial.print(c, HEX);
    }
  }
  Serial.print('"');
}

// Writes one message and waits for the scoreboard's reply, as the app
// does. Returns false, quietly, when not connected.
static bool writeMessage(const char* data, int length) {
  if (!linked) return false;

  bool cut = length > maxWrite;
  if (cut) length = maxWrite;

  unsigned long start = millis();
  bool ok = scoreChar.writeValue((const uint8_t*)data, length, true);
  unsigned long took = millis() - start;

  Serial.print(F("  > "));
  printEscaped(data, length);
  if (ok) {
    Serial.print(F("  ok "));
    Serial.print(took);
    Serial.print(F(" ms"));
  } else {
    Serial.print(F("  FAILED"));
  }
  if (cut) {
    Serial.print(F("  (cut to "));
    Serial.print(maxWrite);
    Serial.print(F(" bytes: the most the link carries)"));
  }
  Serial.println();
  return ok;
}

// Sends <code><value>, the value from a printf-style format.
static void sendf(const char* code, const char* format, ...) {
  char message[MAX_MESSAGE];
  int used = snprintf(message, sizeof(message), "%s", code);

  va_list args;
  va_start(args, format);
  vsnprintf(message + used, sizeof(message) - used, format, args);
  va_end(args);

  writeMessage(message, strlen(message));
}

/* -------------------------------------------------------------
 * MESSAGES
 * ------------------------------------------------------------- */
// One field of a batter: N name, S runs, B balls, D batting number,
// K on strike (1/0). "B1S", "B2N", ...
static void sendBatter(uint8_t slot, char field) {
  char code[4] = { 'B', (char)('1' + slot), field, '\0' };
  const Batter& b = m.bat[slot];

  switch (field) {
    case 'N':
      // The app sends a space when no batter is in.
      sendf(code, "%s", b.player != NOBODY ? BATTERS[b.player] : " ");
      break;
    case 'S': sendf(code, "%d", b.runs); break;
    case 'B': sendf(code, "%d", b.balls); break;
    case 'D': sendf(code, "%d", b.player + 1); break;
    case 'K': sendf(code, "%d", slot == m.striker ? 1 : 0); break;
  }
}

// One field of a bowler: N name, S figures (runs/wickets). "F1N", ...
static void sendBowler(uint8_t slot, char field) {
  char code[4] = { 'F', (char)('1' + slot), field, '\0' };
  const Bowler& b = m.bowl[slot];

  if (field == 'N') {
    sendf(code, "%s", FIELDERS[b.player]);
  } else {
    sendf(code, "%d/%d", b.runs, b.wickets);
  }
}

// OVB overs bowled, OVR overs left: "12.3".
static void sendOvers() {
  int left = OVERS * 6 - m.balls;
  sendf("OVB", "%d.%d", m.balls / 6, m.balls % 6);
  sendf("OVR", "%d.%d", left / 6, left % 6);
}

// RRQ runs still needed, RRR the rate needed per over: "7.4".
static void sendChase() {
  int needed = TARGET - m.runs;
  if (needed < 0) needed = 0;
  int left = OVERS * 6 - m.balls;

  sendf("RRQ", "%d", needed);
  if (left > 0) {
    long tenths = ((long)needed * 60 + left / 2) / left;
    sendf("RRR", "%ld.%ld", tenths / 10, tenths % 10);
  } else {
    sendf("RRR", " ");
  }
}

// BTS "runs/wickets", BTR runs, BTW wickets.
static void sendTeamScore() {
  sendf("BTS", "%d/%d", m.runs, m.wickets);
  sendf("BTR", "%d", m.runs);
  sendf("BTW", "%d", m.wickets);
}

// LWK score when it fell, LWN batter, LWS "runs (balls)", LWD how out,
// LWB bowler, LWF fielder.
static void sendLastWicket() {
  if (!m.anyWicket) {
    const char* const codes[] = { "LWK", "LWN", "LWS", "LWD", "LWB", "LWF" };
    for (const char* code : codes) sendf(code, " ");
    return;
  }
  sendf("LWK", "%d", m.lwScore);
  sendf("LWN", "%s", BATTERS[m.lwPlayer]);
  sendf("LWS", "%d (%d)", m.lwRuns, m.lwBalls);
  sendf("LWD", "%s", m.lwHow);
  sendf("LWB", "%s", m.lwBowler != NOBODY ? FIELDERS[m.lwBowler] : " ");
  sendf("LWF", "%s", m.lwFielder != NOBODY ? FIELDERS[m.lwFielder] : " ");
}

// Everything, in the order the app sends it after connecting.
static void sendFullState() {
  if (!linked) {
    Serial.println(F("Not connected."));
    return;
  }
  Serial.println(F("Full state, as the app sends after connecting:"));
  sendf("BTN", "%s", BATTING_TEAM);
  sendf("FTN", "%s", FIELDING_TEAM);
  sendBatter(0, 'N');
  sendBatter(1, 'N');
  sendBowler(0, 'N');
  sendBowler(0, 'S');
  sendBowler(1, 'N');
  sendBowler(1, 'S');
  sendf("COV", "%s", m.over[0] ? m.over : " ");
  sendOvers();
  sendTeamScore();
  for (uint8_t slot = 0; slot < 2; slot++) {
    sendBatter(slot, 'D');
    sendBatter(slot, 'S');
    sendBatter(slot, 'B');
    sendBatter(slot, 'K');
  }
  sendLastWicket();
  sendChase();
  sendf("BTT", "%d", TARGET);
  sendf("FTS", "%d/%d", FIRST_INNINGS_RUNS, FIRST_INNINGS_WICKETS);
  sendf("FTR", "%d", FIRST_INNINGS_RUNS);
  sendf("FTW", "%d", FIRST_INNINGS_WICKETS);
}

/* -------------------------------------------------------------
 * PLAYING
 * ------------------------------------------------------------- */
static void newMatch() {
  memset(&m, 0, sizeof(m));
  m.bat[0] = { 0, 0, 0 };
  m.bat[1] = { 1, 0, 0 };
  m.striker = 0;
  m.nextBatter = 2;
  m.bowl[0] = { 0, 0, 0 };
  m.bowl[1] = { 1, 0, 0 };
  m.bowling = 0;
  m.lwPlayer = m.lwBowler = m.lwFielder = NOBODY;
}

// A ball as a scorer might see it: mostly dots and singles.
static int randomOutcome() {
  long r = random(100);
  if (r < 6)  return WICKET;
  if (r < 41) return 0;
  if (r < 71) return 1;
  if (r < 81) return 2;
  if (r < 83) return 3;
  if (r < 95) return 4;
  return 6;
}

// The striker is out: records how, for the last-wicket messages.
static void takeWicket(Batter& striker, Bowler& bowler) {
  static const char* const HOW[] = { "b", "lbw", "c", "c", "run out", "st" };
  const char* how = HOW[random(sizeof(HOW) / sizeof(HOW[0]))];
  bool runOut = strcmp(how, "run out") == 0;

  m.wickets++;
  if (!runOut) bowler.wickets++;

  m.anyWicket = true;
  m.lwScore = m.runs;
  m.lwPlayer = striker.player;
  m.lwRuns = striker.runs;
  m.lwBalls = striker.balls;
  m.lwHow = how;
  m.lwBowler = runOut ? NOBODY : bowler.player;
  if (strcmp(how, "st") == 0) {
    m.lwFielder = WICKET_KEEPER;
  } else if (strcmp(how, "c") == 0 || runOut) {
    m.lwFielder = (int8_t)random(2, 11); // not the bowlers
  } else {
    m.lwFielder = NOBODY;
  }
}

static void printScoreLine() {
  Serial.print(m.runs);
  Serial.print('/');
  Serial.print(m.wickets);
  Serial.print(F(" after "));
  Serial.print(m.balls / 6);
  Serial.print('.');
  Serial.print(m.balls % 6);
  Serial.print(F(" overs, chasing "));
  Serial.println(TARGET);
}

// Plays one ball: 'runs' off the bat (0-6), or WICKET. Sends the changes
// the app sends for it.
static void playBall(int runs) {
  if (m.finished) {
    Serial.println(F("The innings is over: n starts a new match."));
    return;
  }

  bool wicket = (runs == WICKET);
  if (wicket) runs = 0;
  uint8_t outSlot = m.striker;
  Batter& striker = m.bat[outSlot];
  Bowler& bowler = m.bowl[m.bowling];

  if (m.balls % 6 == 0) m.over[0] = '\0'; // first ball of an over
  m.balls++;
  striker.balls++;
  m.runs += runs;
  striker.runs += runs;
  bowler.runs += runs;

  char token[4];
  if (wicket) {
    strcpy(token, "W ");
  } else {
    snprintf(token, sizeof(token), "%d ", runs);
  }
  strncat(m.over, token, sizeof(m.over) - strlen(m.over) - 1);

  Serial.print(F("Ball "));
  Serial.print((m.balls - 1) / 6);
  Serial.print('.');
  Serial.print((m.balls - 1) % 6 + 1);
  Serial.print(F(": "));
  Serial.print(FIELDERS[bowler.player]);
  Serial.print(F(" to "));
  Serial.print(BATTERS[striker.player]);
  if (wicket) {
    takeWicket(striker, bowler);
    Serial.print(F(", OUT "));
    Serial.println(m.lwHow);
  } else {
    Serial.print(F(", "));
    Serial.print(runs);
    Serial.println(runs == 1 ? F(" run") : F(" runs"));
  }
  if (!linked) {
    Serial.println(F("  (not connected: sent with the full state on reconnecting)"));
  }

  sendf("COV", "%s", m.over);
  sendOvers();
  sendChase();
  sendTeamScore();
  sendBatter(outSlot, 'S');
  sendBatter(outSlot, 'B');
  sendBowler(m.bowling, 'S');

  if (wicket) {
    // Off the field, then the last-wicket card, then whoever comes in.
    striker.player = NOBODY;
    sendBatter(outSlot, 'N');
    sendLastWicket();
    if (m.wickets < 10 && m.nextBatter < 11) {
      striker = { m.nextBatter++, 0, 0 };
      sendBatter(outSlot, 'N');
      sendBatter(outSlot, 'D');
      sendBatter(outSlot, 'S');
      sendBatter(outSlot, 'B');
    }
  }

  // New batters face the next ball; odd runs and the end of an over
  // change ends.
  bool overDone = (m.balls % 6 == 0);
  if (!wicket && runs % 2 == 1) m.striker ^= 1;
  if (overDone) m.striker ^= 1;
  sendBatter(0, 'K');
  sendBatter(1, 'K');

  const __FlashStringHelper* result = nullptr;
  if (m.runs >= TARGET) {
    result = F("Target reached: won.");
  } else if (m.wickets == 10) {
    result = F("All out: lost.");
  } else if (m.balls == OVERS * 6) {
    result = F("Out of overs: lost.");
  }

  Serial.print(F("  "));
  printScoreLine();
  if (result) {
    Serial.print(F("  "));
    Serial.println(result);
    m.finished = true;
    autoPlay = false;
  } else if (overDone) {
    m.bowling ^= 1;
    Serial.println(F("  End of the over: the other bowler is on."));
  }
}

// Waits while keeping the Bluetooth link serviced.
static void waitMs(unsigned long ms) {
  unsigned long start = millis();
  while (millis() - start < ms) BLE.poll();
}

// Batter names the scoreboard has to tidy up, one every few seconds,
// then the real names back.
static void nameTest() {
  if (!linked) {
    Serial.println(F("Not connected."));
    return;
  }
  struct Step {
    const __FlashStringHelper* note;
    const char* data;
    int length;
  };
  static const char LONG_NAME[] =
    "B1NAlexander Montgomery-Fitzwilliam the Third, Esq.";
  static const char PADDED[] = "B2NLewis Brown\r\n"; // + the '\0' below
  const Step steps[] = {
    { F("Bat A: a 48-letter name (cut to 43, two lines, ends \"...\")"),
      LONG_NAME, (int)strlen(LONG_NAME) },
    { F("Bat B: a name padded with CR, LF and NUL (shows just the name)"),
      PADDED, (int)sizeof(PADDED) },
    { F("Bat A: a space only, no batter in (name goes blank)"), "B1N ", 4 },
    { F("Bat B: the code alone (name goes blank)"), "B2N", 3 },
  };

  for (const Step& step : steps) {
    Serial.println(step.note);
    writeMessage(step.data, step.length);
    waitMs(NAME_TEST_STEP_MS);
  }
  Serial.println(F("Real names back:"));
  sendBatter(0, 'N');
  sendBatter(1, 'N');
}

// A line starting with a capital letter: sent as typed, with \r, \n, \0
// and \\ turned into the bytes they stand for.
static void sendRaw(const char* text) {
  if (!linked) {
    Serial.println(F("Not connected: not sent."));
    return;
  }
  char message[80];
  int length = 0;
  for (const char* p = text; *p && length < (int)sizeof(message); p++) {
    char c = *p;
    if (c == '\\' && p[1]) {
      p++;
      switch (*p) {
        case 'r': c = '\r'; break;
        case 'n': c = '\n'; break;
        case '0': c = '\0'; break;
        default:  c = *p;   break;
      }
    }
    message[length++] = c;
  }
  writeMessage(message, length);
}

/* -------------------------------------------------------------
 * COMMANDS
 * ------------------------------------------------------------- */
static void printHelp() {
  Serial.println(F("Commands (type, then Enter):"));
  Serial.println(F("  b      bowl a ball: random dot, runs, boundary or wicket"));
  Serial.println(F("  0..6   bowl a ball that scores that many runs"));
  Serial.println(F("  w      bowl a ball that takes a wicket"));
  Serial.println(F("  a      play by itself, a ball every 3 s (a again stops)"));
  Serial.println(F("  r      resend the full state (as after connecting)"));
  Serial.println(F("  t      name test: long, padded and empty batter names"));
  Serial.println(F("  n      new match from 0/0"));
  Serial.println(F("  d      disconnect (it reconnects and resends, like the app)"));
  Serial.println(F("  s      status"));
  Serial.println(F("  ?      this list"));
  Serial.println(F("A line starting with a capital letter is sent as typed, e.g."));
  Serial.println(F("BTR150 or B1NJoe Bloggs. \\r \\n \\0 \\\\ send those bytes."));
}

static void printStatus() {
  if (linked) {
    Serial.print(F("Connected to "));
    Serial.print(scoreboard.address());
    Serial.print(F(", writes up to "));
    Serial.print(maxWrite);
    Serial.println(F(" bytes."));
  } else {
    Serial.println(F("Not connected: looking for the scoreboard."));
  }
  printScoreLine();
  for (uint8_t slot = 0; slot < 2; slot++) {
    const Batter& b = m.bat[slot];
    Serial.print(slot == 0 ? F("  Bat A: ") : F("  Bat B: "));
    if (b.player == NOBODY) {
      Serial.println(F("(none)"));
      continue;
    }
    Serial.print(BATTERS[b.player]);
    Serial.print(' ');
    Serial.print(b.runs);
    if (slot == m.striker) Serial.print('*');
    Serial.print(F(" ("));
    Serial.print(b.balls);
    Serial.println(')');
  }
  Serial.println(autoPlay ? F("Playing by itself.") : F("Waiting for commands."));
}

static void handleCommand(const char* line) {
  if (line[0] >= 'A' && line[0] <= 'Z') {
    sendRaw(line);
    return;
  }
  char command = line[0];
  if (line[1] != '\0') command = '\0'; // more than one letter: unknown

  if (command >= '0' && command <= '6') {
    playBall(command - '0');
    return;
  }
  switch (command) {
    case 'b': playBall(randomOutcome()); break;
    case 'w': playBall(WICKET); break;
    case 'a':
      autoPlay = !autoPlay && !m.finished;
      lastAutoBall = millis();
      Serial.println(autoPlay ? F("Playing by itself.") : F("Stopped."));
      break;
    case 'r': sendFullState(); break;
    case 't': nameTest(); break;
    case 'n':
      newMatch();
      Serial.println(F("New match."));
      sendFullState();
      break;
    case 'd':
      if (linked) {
        Serial.println(F("Disconnecting."));
        scoreboard.disconnect();
      } else {
        Serial.println(F("Not connected."));
      }
      break;
    case 's': printStatus(); break;
    case '?':
    case 'h': printHelp(); break;
    default:
      Serial.print(F("Unknown command: "));
      Serial.println(line);
      Serial.println(F("Type ? for the list."));
      break;
  }
}

static void readSerial() {
  static char line[80];
  static int length = 0;

  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\r' || c == '\n') {
      if (length == 0) continue; // the second half of CR LF
      line[length] = '\0';
      handleCommand(line);
      length = 0;
    } else if (length < (int)sizeof(line) - 1) {
      line[length++] = c;
    }
  }
}

/* -------------------------------------------------------------
 * FINDING THE SCOREBOARD
 * ------------------------------------------------------------- */
// The packet size agreed with the scoreboard. ArduinoBLE keeps it per
// connection handle without saying which handle a device has; with only
// one connection, the handle in use is this one.
static uint16_t linkMtu() {
  for (uint16_t handle = 0; handle < 16; handle++) {
    if (ATT.connected(handle)) return ATT.mtu(handle);
  }
  return MIN_MTU;
}

static void connectTo(BLEDevice device) {
  BLE.stopScan();
  scanning = false;

  Serial.print(F("Found the scoreboard ("));
  Serial.print(device.address());
  Serial.println(F("), connecting..."));
  if (!device.connect()) {
    Serial.println(F("Couldn't connect; trying again."));
    return;
  }
  if (!device.discoverService(SERVICE_UUID)) {
    Serial.println(F("Connected, but the scoreboard service wasn't found."));
    device.disconnect();
    return;
  }
  BLECharacteristic characteristic = device.characteristic(CHAR_UUID);
  if (!characteristic || !characteristic.canWrite()) {
    Serial.println(F("Connected, but the score characteristic can't be written."));
    device.disconnect();
    return;
  }

  scoreboard = device;
  scoreChar = characteristic;
  linked = true;
  maxWrite = linkMtu() - WRITE_OVERHEAD;
  Serial.print(F("Connected. Writes up to "));
  Serial.print(maxWrite);
  Serial.println(F(" bytes. Full state in 1.5 s, like the app."));
  fullStateDueAt = millis() + FULL_STATE_DELAY_MS;
  if (fullStateDueAt == 0) fullStateDueAt = 1;
}

/* -------------------------------------------------------------
 * SETUP AND LOOP
 * ------------------------------------------------------------- */
void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.println();
  Serial.println(F("Play-Cricket app simulator"));

  randomSeed(analogRead(A0) ^ micros());
  newMatch();

  if (!BLE.begin()) {
    Serial.println(F("BLE.begin() failed. The WiFi/BLE module may need newer"));
    Serial.println(F("firmware: Arduino IDE > Tools > Firmware Updater."));
    while (true) {}
  }

  // What ArduinoBLE does on other boards, capped at WANTED_MTU: a packet
  // can't be bigger than the radio's buffer, less 9 bytes of headers.
  uint16_t packetLength;
  uint8_t packets;
  if (HCI.readLeBufferSize(packetLength, packets) == 0) {
    uint16_t mtu = packetLength > 9 ? packetLength - 9 : MIN_MTU;
    if (mtu > WANTED_MTU) mtu = WANTED_MTU;
    if (mtu > MIN_MTU) ATT.setMaxMtu(mtu);
    Serial.print(F("Radio packets: "));
    Serial.print(packetLength);
    Serial.print(F(" bytes; asking for a packet size of "));
    Serial.println(mtu > MIN_MTU ? mtu : MIN_MTU);
  }

  printHelp();
}

void loop() {
  BLE.poll();

  if (linked && !scoreboard.connected()) {
    linked = false;
    fullStateDueAt = 0;
    Serial.println(F("Disconnected."));
  }

  if (!linked) {
    if (!scanning) {
      Serial.println(F("Looking for the scoreboard (PlayCricketScorer)..."));
      BLE.scanForUuid(SERVICE_UUID);
      scanning = true;
    }
    BLEDevice found = BLE.available();
    if (found) connectTo(found);
  }

  if (linked && fullStateDueAt != 0 && (long)(millis() - fullStateDueAt) >= 0) {
    fullStateDueAt = 0;
    sendFullState();
  }

  readSerial();

  if (autoPlay && millis() - lastAutoBall >= AUTO_BALL_INTERVAL_MS) {
    lastAutoBall = millis();
    playBall(randomOutcome());
  }
}
