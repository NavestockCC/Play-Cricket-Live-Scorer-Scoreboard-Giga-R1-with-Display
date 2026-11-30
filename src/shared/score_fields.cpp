#include "score_fields.h"
#include <string.h>

// Same order as ScoreFieldId.
const ScoreFieldInfo SCORE_FIELDS[FIELD_COUNT] = {
  {"B1S", "Bat A",   3, "B1N"},   // FIELD_BAT_A
  {"BTR", "Score",   3, nullptr}, // FIELD_SCORE
  {"B2S", "Bat B",   3, "B2N"},   // FIELD_BAT_B
  {"OVB", "Overs",   2, nullptr}, // FIELD_OVERS -- value may include a decimal ("12.3")
  {"BTW", "Wickets", 1, nullptr}, // FIELD_WICKETS
  {"BTT", "Target",  3, nullptr}, // FIELD_TARGET
};

ScoreFieldId findScoreField(const char* message) {
  if (message == nullptr || strlen(message) <= (size_t)SCORE_CODE_LENGTH) return FIELD_COUNT;
  for (int i = 0; i < FIELD_COUNT; i++) {
    if (strncmp(message, SCORE_FIELDS[i].code, SCORE_CODE_LENGTH) == 0) return (ScoreFieldId)i;
  }
  return FIELD_COUNT;
}

int parseScoreValue(const char* message) {
  const char* text = message + SCORE_CODE_LENGTH;
  int result = 0;
  for (int i = 0; text[i] >= '0' && text[i] <= '9'; i++) {
    result = (result * 10) + (text[i] - '0');
  }
  return result;
}

ScoreFieldId findNameField(const char* message) {
  if (message == nullptr || strlen(message) < (size_t)SCORE_CODE_LENGTH) return FIELD_COUNT;
  for (int i = 0; i < FIELD_COUNT; i++) {
    const char* nameCode = SCORE_FIELDS[i].nameCode;
    if (nameCode != nullptr && strncmp(message, nameCode, SCORE_CODE_LENGTH) == 0) {
      return (ScoreFieldId)i;
    }
  }
  return FIELD_COUNT;
}

void parseNameValue(const char* message, char* out, size_t size) {
  if (size == 0) return;
  const char* start = message + SCORE_CODE_LENGTH;
  const char* end = start + strlen(start);
  // Drop padding at either end: spaces and control characters (CR, LF).
  while (start < end && (unsigned char)*start <= ' ') start++;
  while (end > start && (unsigned char)end[-1] <= ' ') end--;

  size_t length = end - start;
  if (length > size - 1) length = size - 1;
  memcpy(out, start, length);
  out[length] = '\0';
}
