#ifndef SCORE_FIELDS_H
#define SCORE_FIELDS_H

// The six score fields, shared by both cores: the M4 maps incoming BLE
// messages to a field and drives its digits, the M7 maps the same messages
// to that field's score card. The two batters' cards also show the
// batter's name, from its own message (touchscreen only: the 7-segment
// board can't show names).
//
// Every BLE message is <3-letter code><value>, e.g. "BTR142", "OVB12.3" or
// "B1NTom Smith".

#include <stddef.h>

enum ScoreFieldId {
  FIELD_BAT_A,
  FIELD_SCORE,
  FIELD_BAT_B,
  FIELD_OVERS,
  FIELD_WICKETS,
  FIELD_TARGET,
  FIELD_COUNT
};

struct ScoreFieldInfo {
  const char* code;     // 3-letter BLE code
  const char* label;    // heading on the M7's score card
  int digits;           // physical 7-segment digits on the scoreboard
  const char* nameCode; // 3-letter BLE code of the batter's name, or nullptr
};

// Indexed by ScoreFieldId.
extern const ScoreFieldInfo SCORE_FIELDS[FIELD_COUNT];

const int SCORE_CODE_LENGTH = 3;

// Largest number of digits any single field uses.
const int MAX_FIELD_DIGITS = 3;

// Returns the field whose code starts 'message', or FIELD_COUNT if the
// message is too short (code + at least one value character) or the code
// is unknown.
ScoreFieldId findScoreField(const char* message);

// The whole-number value of a message: the digits after the code, stopping
// at a decimal point or any other non-digit ("OVB12.3" -> 12, "BTR142" ->
// 142). The physical board shows whole overs only.
int parseScoreValue(const char* message);

// Returns the field whose nameCode starts 'message' (FIELD_BAT_A for
// "B1NTom Smith"), or FIELD_COUNT if none does. The name may be empty:
// the app sends "B1N" (or "B1N ") when no batter is in.
ScoreFieldId findNameField(const char* message);

// Copies the name in a name message into 'out' (at most size - 1
// characters), without the spaces and control characters the app may pad
// it with. Empty when no batter is in.
void parseNameValue(const char* message, char* out, size_t size);

#endif
