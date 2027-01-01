// Play-Cricket app simulator, for an Arduino Nano ESP32.
//
// Connects to the scoreboard ("PlayCricketScorer") over Bluetooth LE and
// sends what the Play-Cricket Scorer app sends in its "Generic" scoreboard
// modes, so the scoreboard can be tested without a phone: one
// <3-letter code><value> message per write, each waiting for the
// scoreboard's reply before the next, as the app does.
//
// It replays a real match, both innings, one ball at a time, starting as
// soon as the board has power and taking about as long as the match did
// (MATCH_HOURS). Serial Monitor commands control it (115200 baud; type a
// command and press Enter, ? lists them). The match is in real_match.h,
// which make_match.py writes from a Cricsheet file. A made-up run chase,
// where you choose what each ball does, is there for quick tests ('m').
//
// Like the app, it sends the whole match state 1.5 s after every
// (re)connect, then a batch of changes after each ball. Balls played while
// disconnected are caught up by that full state, as with the app.
//
// The codes, and the order the app sends them in, come from captures of
// the real app on the scoreboard's debug build. Formats of values the
// scoreboard doesn't show (bowling figures, last wicket, run rates) are
// best guesses, and so is what's sent for the target in a first innings
// (0, with the rate and runs needed blank).
//
// The scoreboard takes one connection at a time: disconnect the phone
// first.

#include <Arduino.h>
#include <ArduinoBLE.h>
#include <esp32-hal-tinyusb.h>
#include <stdarg.h>
// For the link's packet size, which ArduinoBLE's public API doesn't cover.
#include <utility/ATT.h>
#include "match.h"
#include "real_match.h"

const char SERVICE_UUID[] = "5a0d6a15-b664-4304-8530-3a0ec53e5bc1";
const char CHAR_UUID[]    = "df531f62-fc0b-40ce-81b2-32a6262ea440";

const uint16_t MIN_MTU = 23;   // Bluetooth's minimum packet size (ATT MTU)
const int WRITE_OVERHEAD = 3;  // bytes of a packet a write's header takes

// Longest message sent: what the scoreboard's characteristic takes.
const int MAX_MESSAGE = 200;

// How long to wait at startup for Serial Monitor to open. It runs without.
const unsigned long SERIAL_WAIT_MS = 3000;

// Like the app: the full state this long after connecting.
const unsigned long FULL_STATE_DELAY_MS = 1500;
// How long the real match takes when it plays by itself, both innings. The
// balls are spread evenly over it. 'a3' plays a ball every 3 s instead.
const float MATCH_HOURS = 4;
// Between balls of the made-up match.
const int PRETEND_BALL_SECONDS = 3;
// Between the steps of the name test ('t'), to see each on the screen.
const unsigned long NAME_TEST_STEP_MS = 2500;

/* -------------------------------------------------------------
 * THE MADE-UP MATCH
 * ------------------------------------------------------------- */
// Batting order. No. 5's name is longer than the 43 characters the
// scoreboard keeps, to see it cut, wrapped and ended with "...".
static const char* const PRETEND_BATTERS[11] = {
  "Tom Smith", "Will Jones", "Lewis Brown", "Dan Patel",
  "Alexander Montgomery-Fitzwilliam the Third, Esq.",
  "Sam O'Neill", "Raj Krishnamurthy", "Oliver Wright", "Jack Turner",
  "George Hall", "Ali Khan",
};

// Fielding side: the first two bowl alternate overs, the last keeps wicket.
static const char* const PRETEND_FIELDERS[11] = {
  "Mark Evans", "Rob Hughes", "Pete Morgan", "Simon Lee", "Gary Price",
  "Neil Cooper", "Ian Bell-Ward", "Phil Owen", "Kev Marsh", "Andy Pope",
  "Steve Dyer",
};
const int8_t PRETEND_KEEPER = 10;

// A chase of 150 in 20 overs.
static const Innings PRETEND_INNINGS = {
  "Lower Wickham CC", "Upper Stumpton CC",
  PRETEND_BATTERS, 11, PRETEND_FIELDERS, 11,
  nullptr, 0, 20, 150, 149, 7,
  "",
};

const int WICKET = -1; // pretendBall()'s 'runs' for a ball that takes a wicket

/* -------------------------------------------------------------
 * THE MATCH SO FAR
 * ------------------------------------------------------------- */
struct Match {
  const Innings* innings;
  int next;           // the ball to play next, in innings->balls
  int runs, wickets;
  int balls;          // legal balls bowled

  // By player number.
  int batRuns[MAX_PLAYERS], batBalls[MAX_PLAYERS];
  int bowlRuns[MAX_PLAYERS], bowlWickets[MAX_PLAYERS];

  int8_t bat[2];      // who's in: slot 0 is the app's "B1", slot 1 "B2"
  uint8_t striker;    // slot on strike
  int8_t bowl[2];     // one per end: slot 0 is "F1", slot 1 "F2"
  int8_t nextBatter;  // made-up match only
  char over[48];      // this over so far, e.g. "1 1wd 4 W "
  bool overOpen;      // it has started and isn't finished
  bool finished;

  // Last wicket
  int8_t lwPlayer;    // NOBODY until one falls
  int lwScore;        // team score when it fell
  HowOut lwHow;
  int8_t lwBowler;    // NOBODY if the bowler gets no credit
  int8_t lwFielder;
};

static Match m;

static bool isRealMatch() { return m.innings->balls != nullptr; }
static bool isFirstInnings() { return m.innings == &REAL_INNINGS[0]; }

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
static unsigned long autoInterval = 0; // ms between balls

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
  char message[MAX_MESSAGE + 1];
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
  int8_t player = m.bat[slot];
  bool in = player != NOBODY;

  switch (field) {
    case 'N':
      // The app sends a space when no batter is in.
      sendf(code, "%s", in ? m.innings->batters[player] : " ");
      break;
    case 'S': sendf(code, "%d", in ? m.batRuns[player] : 0); break;
    case 'B': sendf(code, "%d", in ? m.batBalls[player] : 0); break;
    case 'D': sendf(code, "%d", player + 1); break;
    case 'K': sendf(code, "%d", slot == m.striker ? 1 : 0); break;
  }
}

// One field of a bowler: N name, S figures (runs/wickets). "F1N", ...
static void sendBowler(uint8_t slot, char field) {
  char code[4] = { 'F', (char)('1' + slot), field, '\0' };
  int8_t player = m.bowl[slot];

  if (player == NOBODY) { // that end's first over is still to come
    sendf(code, " ");
  } else if (field == 'N') {
    sendf(code, "%s", m.innings->fielders[player]);
  } else {
    sendf(code, "%d/%d", m.bowlRuns[player], m.bowlWickets[player]);
  }
}

// OVB overs bowled, OVR overs left: "12.3".
static void sendOvers() {
  int left = m.innings->overs * 6 - m.balls;
  sendf("OVB", "%d.%d", m.balls / 6, m.balls % 6);
  sendf("OVR", "%d.%d", left / 6, left % 6);
}

// RRQ runs still needed, RRR the rate needed per over: "7.4".
// Blank in a first innings.
static void sendChase() {
  if (m.innings->target == 0) {
    sendf("RRQ", " ");
    sendf("RRR", " ");
    return;
  }
  int needed = m.innings->target - m.runs;
  if (needed < 0) needed = 0;
  int left = m.innings->overs * 6 - m.balls;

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

// Indexed by HowOut.
static const char* const HOW_OUT_TEXT[] = {
  "", "b", "c", "c & b", "lbw", "st", "hit wicket", "run out", "out",
};

// LWK score when it fell, LWN batter, LWS "runs (balls)", LWD how out,
// LWB bowler, LWF fielder.
static void sendLastWicket() {
  if (m.lwPlayer == NOBODY) {
    const char* const codes[] = { "LWK", "LWN", "LWS", "LWD", "LWB", "LWF" };
    for (const char* code : codes) sendf(code, " ");
    return;
  }
  const Innings& innings = *m.innings;
  sendf("LWK", "%d", m.lwScore);
  sendf("LWN", "%s", innings.batters[m.lwPlayer]);
  sendf("LWS", "%d (%d)", m.batRuns[m.lwPlayer], m.batBalls[m.lwPlayer]);
  sendf("LWD", "%s", HOW_OUT_TEXT[m.lwHow]);
  sendf("LWB", "%s", m.lwBowler != NOBODY ? innings.fielders[m.lwBowler] : " ");
  sendf("LWF", "%s", m.lwFielder != NOBODY ? innings.fielders[m.lwFielder] : " ");
}

// Everything, in the order the app sends it after connecting.
static void sendFullState() {
  if (!linked) {
    Serial.println(F("Not connected."));
    return;
  }
  Serial.println(F("Full state, as the app sends after connecting:"));
  sendf("BTN", "%s", m.innings->battingTeam);
  sendf("FTN", "%s", m.innings->fieldingTeam);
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
  sendf("BTT", "%d", m.innings->target);
  sendf("FTS", "%d/%d", m.innings->otherRuns, m.innings->otherWickets);
  sendf("FTR", "%d", m.innings->otherRuns);
  sendf("FTW", "%d", m.innings->otherWickets);
}

/* -------------------------------------------------------------
 * PLAYING
 * ------------------------------------------------------------- */
// Puts these two at the crease. Whoever was already in keeps their slot; a
// new batter takes the slot of the one who left. Returns the slots that
// changed, as bits.
static uint8_t setBatters(int8_t striker, int8_t nonStriker) {
  uint8_t changed = 0;
  for (int8_t player : { striker, nonStriker }) {
    if (m.bat[0] == player || m.bat[1] == player) continue;
    uint8_t slot = (m.bat[0] == striker || m.bat[0] == nonStriker) ? 1 : 0;
    m.bat[slot] = player;
    changed |= 1 << slot;
  }
  m.striker = (m.bat[0] == striker) ? 0 : 1;
  return changed;
}

static void startInnings(const Innings& innings) {
  memset(&m, 0, sizeof(m));
  m.innings = &innings;
  m.bat[0] = 0;
  m.bat[1] = 1;
  m.bowl[0] = innings.balls ? innings.balls[0].bowler : 0;
  m.bowl[1] = NOBODY;
  m.nextBatter = 2;
  m.lwPlayer = m.lwBowler = m.lwFielder = NOBODY;
  if (innings.balls) setBatters(innings.balls[0].striker, innings.balls[0].nonStriker);
}

static void printTeams() {
  Serial.print(m.innings->battingTeam);
  Serial.print(F(" batting against "));
  Serial.print(m.innings->fieldingTeam);
  Serial.println(isRealMatch() ? (isFirstInnings() ? F(" (first innings)") : F(" (second innings)"))
                               : F(" (made-up match)"));
}

static void printScoreLine() {
  Serial.print(m.runs);
  Serial.print('/');
  Serial.print(m.wickets);
  Serial.print(F(" after "));
  Serial.print(m.balls / 6);
  Serial.print('.');
  Serial.print(m.balls % 6);
  Serial.print(F(" overs"));
  if (m.innings->target) {
    Serial.print(F(", chasing "));
    Serial.print(m.innings->target);
  }
  Serial.println();
}

static int ballTotal(const Ball& b) {
  return b.batRuns + b.wides + b.noBalls + b.byes + b.legByes;
}

// What kind of extras a ball had, as short as on a scoresheet; "" if none.
static const char* extrasText(const Ball& b) {
  if (b.wides) return "wd";
  if (b.noBalls) return "nb";
  if (b.byes) return "b";
  if (b.legByes) return "lb";
  return "";
}

// "Ball 12.3: Bowler to Batter, 4", "..., 1wd", "..., OUT c".
static void printBall(const Ball& b) {
  Serial.print(F("Ball "));
  Serial.print(m.balls / 6);
  Serial.print('.');
  Serial.print(m.balls % 6 + 1);
  Serial.print(F(": "));
  Serial.print(m.innings->fielders[b.bowler]);
  Serial.print(F(" to "));
  Serial.print(m.innings->batters[b.striker]);
  Serial.print(F(", "));
  if (b.how == NOT_OUT || ballTotal(b) > 0) {
    Serial.print(ballTotal(b));
    Serial.print(extrasText(b));
    if (b.how != NOT_OUT) Serial.print(F(", "));
  }
  if (b.how != NOT_OUT) {
    Serial.print(m.innings->batters[b.out]);
    Serial.print(F(" OUT "));
    Serial.print(HOW_OUT_TEXT[b.how]);
  }
  Serial.println();
}

// Adds one ball to the score. Leaves the batters where they were: who
// faces next is up to setBatters().
static void scoreBall(const Ball& b) {
  uint8_t end = (m.balls / 6) % 2;
  bool legal = !b.wides && !b.noBalls;
  int total = ballTotal(b);

  // The first ball of an over: the last one is still shown until now.
  if (m.balls % 6 == 0 && !m.overOpen) m.over[0] = '\0';
  m.overOpen = true;

  m.bowl[end] = b.bowler;
  m.runs += total;
  m.batRuns[b.striker] += b.batRuns;
  if (!b.wides) m.batBalls[b.striker]++;
  m.bowlRuns[b.bowler] += b.batRuns + b.wides + b.noBalls;

  char token[12];
  if (b.how == NOT_OUT) {
    snprintf(token, sizeof(token), "%d%s ", total, extrasText(b));
  } else if (total > 0) {
    snprintf(token, sizeof(token), "%dW ", total);
  } else {
    strcpy(token, "W ");
  }
  strncat(m.over, token, sizeof(m.over) - strlen(m.over) - 1);

  if (b.how != NOT_OUT) {
    bool credited = b.how != RUN_OUT && b.how != OTHER_OUT;
    m.wickets++;
    if (credited) m.bowlWickets[b.bowler]++;
    m.lwPlayer = b.out;
    m.lwScore = m.runs;
    m.lwHow = b.how;
    m.lwBowler = credited ? b.bowler : NOBODY;
    m.lwFielder = b.fielder;
  }

  if (legal) m.balls++;
  if (legal && m.balls % 6 == 0) m.overOpen = false;
}

// Moves past the ball just played: who's at the crease for the next one.
// Returns the slots that got a new batter, as bits.
static uint8_t moveOn(const Ball& b) {
  if (isRealMatch()) {
    if (++m.next >= m.innings->ballCount) {
      m.finished = true;
      return 0;
    }
    const Ball& next = m.innings->balls[m.next];
    return setBatters(next.striker, next.nonStriker);
  }

  m.finished = m.runs >= m.innings->target || m.wickets == 10 ||
               m.balls == m.innings->overs * 6;
  if (m.wickets == 10) return 0;

  // New batters face the next ball; odd runs and the end of an over
  // change ends.
  int8_t striker = b.striker, nonStriker = b.nonStriker;
  if (b.how != NOT_OUT) striker = m.nextBatter++;
  bool swap = b.batRuns % 2 == 1;
  if (m.balls % 6 == 0) swap = !swap;
  return swap ? setBatters(nonStriker, striker) : setBatters(striker, nonStriker);
}

static const char* resultText() {
  if (isRealMatch()) return m.innings->result;
  if (m.runs >= m.innings->target) return "Target reached: won.";
  return m.wickets == 10 ? "All out: lost." : "Out of overs: lost.";
}

// Plays one ball and sends the changes the app sends for it.
static void playBall(const Ball& b) {
  uint8_t end = (m.balls / 6) % 2;
  uint8_t facing = m.striker;
  bool newBowler = m.bowl[end] != b.bowler;

  printBall(b);
  if (!linked) {
    Serial.println(F("  (not connected: sent with the full state on reconnecting)"));
  }
  scoreBall(b);

  if (newBowler) sendBowler(end, 'N');
  sendf("COV", "%s", m.over);
  sendOvers();
  sendChase();
  sendTeamScore();
  sendBatter(facing, 'S');
  sendBatter(facing, 'B');
  sendBowler(end, 'S');

  if (b.how != NOT_OUT) {
    // Off the field, then the last-wicket card, then whoever comes in.
    uint8_t outSlot = (m.bat[0] == b.out) ? 0 : 1;
    m.bat[outSlot] = NOBODY;
    sendBatter(outSlot, 'N');
    sendLastWicket();
  }

  uint8_t changed = moveOn(b);
  for (uint8_t slot = 0; slot < 2; slot++) {
    if (!(changed & (1 << slot))) continue;
    sendBatter(slot, 'N');
    sendBatter(slot, 'D');
    sendBatter(slot, 'S');
    sendBatter(slot, 'B');
  }
  sendBatter(0, 'K');
  sendBatter(1, 'K');

  Serial.print(F("  "));
  printScoreLine();
  if (m.finished) {
    Serial.print(F("  "));
    Serial.println(resultText());
    if (!isFirstInnings()) autoPlay = false;
  }
}

static void beginInnings(const Innings& innings) {
  startInnings(innings);
  printTeams();
  sendFullState();
}

// The next ball of the real match; after the first innings, the start of
// the second.
static void playNextRealBall() {
  if (!m.finished) {
    playBall(m.innings->balls[m.next]);
  } else if (isFirstInnings()) {
    beginInnings(REAL_INNINGS[1]);
  } else {
    Serial.println(F("The match is over: n starts it again."));
  }
}

// A ball of the made-up match: 'runs' off the bat (0-6), or WICKET.
static void playPretendBall(int runs) {
  if (m.finished) {
    Serial.println(F("The innings is over: n starts a new match."));
    return;
  }
  Ball b = {};
  b.bowler = (m.balls / 6) % 2;
  b.striker = m.bat[m.striker];
  b.nonStriker = m.bat[m.striker ^ 1];
  b.how = NOT_OUT;
  b.out = b.fielder = NOBODY;

  if (runs == WICKET) {
    static const HowOut HOW[] = { BOWLED, LBW, CAUGHT, CAUGHT, RUN_OUT, STUMPED };
    b.how = HOW[random(sizeof(HOW) / sizeof(HOW[0]))];
    b.out = b.striker;
    if (b.how == STUMPED) {
      b.fielder = PRETEND_KEEPER;
    } else if (b.how == CAUGHT || b.how == RUN_OUT) {
      b.fielder = (int8_t)random(2, 11); // not the bowlers
    }
  } else {
    b.batRuns = runs;
  }
  playBall(b);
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

static void playNextBall() {
  if (isRealMatch()) {
    playNextRealBall();
  } else {
    playPretendBall(randomOutcome());
  }
}

// Plays on to the end of the over.
static void playOver() {
  do {
    playNextBall();
    BLE.poll();
  } while (!m.finished && m.overOpen);
}

// Jumps to where the real innings stood after 'balls' legal balls (or its
// end, if it was shorter), then sends it all at once.
static void goToBall(int balls) {
  startInnings(*m.innings);
  while (m.balls < balls && !m.finished) {
    const Ball& b = m.innings->balls[m.next];
    scoreBall(b);
    if (b.how != NOT_OUT) m.bat[m.bat[0] == b.out ? 0 : 1] = NOBODY;
    moveOn(b);
  }
  printTeams();
  printScoreLine();
  if (m.finished) Serial.println(resultText());
  sendFullState();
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
  char message[MAX_MESSAGE];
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
  Serial.println(F("  b      bowl the next ball"));
  Serial.println(F("  o      bowl to the end of the over"));
  Serial.println(F("  a      stop playing by itself, or carry on at match pace"));
  Serial.println(F("  a3     play by itself, a ball every 3 s (any number of seconds)"));
  Serial.println(F("  g35    go to 35 overs into this innings (g35.2: 35.2 overs)"));
  Serial.println(F("  i1 i2  go to the start of the first or second innings"));
  Serial.println(F("  n      start the match again"));
  Serial.println(F("  m      switch between the real match and a made-up one"));
  Serial.println(F("  0..6 w in the made-up match: bowl that many runs, or a wicket"));
  Serial.println(F("  r      resend the full state (as after connecting)"));
  Serial.println(F("  t      name test: long, padded and empty batter names"));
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
  if (isRealMatch()) Serial.println(REAL_MATCH_TITLE);
  printTeams();
  printScoreLine();
  for (uint8_t slot = 0; slot < 2; slot++) {
    int8_t player = m.bat[slot];
    Serial.print(slot == 0 ? F("  Bat A: ") : F("  Bat B: "));
    if (player == NOBODY) {
      Serial.println(F("(none)"));
      continue;
    }
    Serial.print(m.innings->batters[player]);
    Serial.print(' ');
    Serial.print(m.batRuns[player]);
    if (slot == m.striker) Serial.print('*');
    Serial.print(F(" ("));
    Serial.print(m.batBalls[player]);
    Serial.println(')');
  }
  Serial.println(autoPlay ? F("Playing by itself.") : F("Waiting for commands."));
}

// Between balls, unless told otherwise. The real match has one more step
// than it has balls: the change of innings.
static unsigned long usualInterval() {
  if (!isRealMatch()) return PRETEND_BALL_SECONDS * 1000UL;
  int steps = REAL_INNINGS[0].ballCount + 1 + REAL_INNINGS[1].ballCount;
  return (unsigned long)(MATCH_HOURS * 3600 * 1000 / steps);
}

static void startAutoPlay() {
  autoPlay = !m.finished || isFirstInnings();
  lastAutoBall = millis();
  if (!autoPlay) {
    Serial.println(F("The match is over: n starts it again."));
    return;
  }
  Serial.print(F("Playing by itself, a ball every "));
  Serial.print((autoInterval + 500) / 1000);
  Serial.println(F(" s."));
}

static void handleCommand(const char* line) {
  if (line[0] >= 'A' && line[0] <= 'Z') {
    sendRaw(line);
    return;
  }
  char command = line[0];
  const char* rest = line + 1;

  // The commands that take a number.
  if (command == 'g' && *rest >= '0' && *rest <= '9') {
    const char* point = strchr(rest, '.');
    int balls = atoi(rest) * 6 + (point ? atoi(point + 1) : 0);
    if (isRealMatch()) {
      goToBall(balls);
    } else {
      Serial.println(F("Only in the real match: m switches to it."));
    }
    return;
  }
  if (command == 'i' && (*rest == '1' || *rest == '2') && rest[1] == '\0') {
    beginInnings(REAL_INNINGS[*rest - '1']);
    return;
  }
  if (command == 'a' && *rest) {
    int seconds = atoi(rest);
    if (seconds > 0) {
      autoInterval = seconds * 1000UL;
      startAutoPlay();
      return;
    }
  }
  if (*rest) command = '\0'; // anything else longer than a letter: unknown

  if ((command >= '0' && command <= '6') || command == 'w') {
    if (isRealMatch()) {
      Serial.println(F("Only in the made-up match: m switches to it."));
    } else {
      playPretendBall(command == 'w' ? WICKET : command - '0');
    }
    return;
  }
  switch (command) {
    case 'b': playNextBall(); break;
    case 'o': playOver(); break;
    case 'a':
      if (autoPlay) {
        autoPlay = false;
        Serial.println(F("Stopped."));
      } else {
        autoInterval = usualInterval();
        startAutoPlay();
      }
      break;
    case 'r': sendFullState(); break;
    case 't': nameTest(); break;
    case 'n': beginInnings(isRealMatch() ? REAL_INNINGS[0] : PRETEND_INNINGS); break;
    case 'm':
      autoPlay = false;
      beginInnings(isRealMatch() ? PRETEND_INNINGS : REAL_INNINGS[0]);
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
  static char line[2 * MAX_MESSAGE]; // room for \r, \n... escapes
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
 * USB AFTER THE COMPUTER SLEEPS
 * ------------------------------------------------------------- */
// When the computer wakes up, the board's USB port can be left dead: no
// serial output, commands or uploads until a reset, though the match plays
// on. Leaving the USB bus and joining it again, as if the cable had been
// pulled, makes the computer set the port up afresh.
const unsigned long USB_SETTLE_MS = 1000; // after waking, before leaving
const unsigned long USB_AWAY_MS = 500;    // off the bus
const unsigned long USB_RETRY_MS = 10000; // for the computer to set it up

static void keepUsbAlive() {
  enum State { UP, ASLEEP, SETTLING, AWAY, REJOINING };
  static State state = UP;
  static unsigned long since = 0;
  static bool wasUp = false; // never on a charger: nothing to keep alive

  if (tud_mounted()) wasUp = true;
  if (!wasUp) return;

  unsigned long now = millis();
  State next = state;
  switch (state) {
    case UP:
      if (tud_suspended()) next = ASLEEP;
      else if (!tud_mounted()) next = SETTLING;
      break;
    case ASLEEP:
      if (!tud_suspended()) next = SETTLING;
      break;
    case SETTLING:
      if (tud_suspended()) next = ASLEEP;
      else if (now - since >= USB_SETTLE_MS) {
        tud_disconnect();
        next = AWAY;
      }
      break;
    case AWAY:
      if (now - since >= USB_AWAY_MS) {
        tud_connect();
        next = REJOINING;
      }
      break;
    case REJOINING:
      if (tud_mounted()) next = UP;
      else if (tud_suspended()) next = ASLEEP;
      else if (now - since >= USB_RETRY_MS) next = SETTLING;
      break;
  }
  if (next != state) {
    state = next;
    since = now;
  }
}

/* -------------------------------------------------------------
 * SETUP AND LOOP
 * ------------------------------------------------------------- */
void setup() {
  Serial.begin(115200);
  unsigned long start = millis();
  while (!Serial && millis() - start < SERIAL_WAIT_MS) delay(10);
  Serial.println();
  Serial.println(F("Play-Cricket app simulator"));

  Serial.println(REAL_MATCH_TITLE);

  // No randomSeed(): without one, random() uses the ESP32's hardware
  // random numbers.
  startInnings(REAL_INNINGS[0]);

  if (!BLE.begin()) {
    Serial.println(F("BLE.begin() failed. Press the reset button to try again."));
    while (true) delay(1000);
  }

  printHelp();

  // Starts the match straight away, with or without a computer or the
  // scoreboard: the full state catches the scoreboard up when it connects.
  autoInterval = usualInterval();
  startAutoPlay();
}

void loop() {
  BLE.poll();
  keepUsbAlive();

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

  if (autoPlay && millis() - lastAutoBall >= autoInterval) {
    lastAutoBall = millis();
    playNextBall();
  }
}
