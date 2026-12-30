#ifndef MATCH_H
#define MATCH_H

#include <stdint.h>

// A match as data: what make_match.py writes to real_match.h, and what the
// simulator plays. Players are numbers: a position in the innings' batters
// or fielders.

const int8_t NOBODY = -1;
const int MAX_PLAYERS = 16; // on one side, with substitute fielders

enum HowOut : uint8_t {
  NOT_OUT, BOWLED, CAUGHT, CAUGHT_AND_BOWLED, LBW, STUMPED, HIT_WICKET,
  RUN_OUT, OTHER_OUT // the bowler gets no credit for these last two
};

struct Ball {
  int8_t bowler;     // in fielders
  int8_t striker;    // in batters, like nonStriker and out
  int8_t nonStriker;
  uint8_t batRuns;   // off the bat
  uint8_t wides, noBalls, byes, legByes; // runs of each
  HowOut how;
  int8_t out;        // who's out, or NOBODY
  int8_t fielder;    // who caught, stumped or ran them out, or NOBODY
};

struct Innings {
  const char* battingTeam;
  const char* fieldingTeam;
  const char* const* batters; // in batting order
  int batterCount;
  const char* const* fielders;
  int fielderCount;
  const Ball* balls;          // nullptr: made up as it goes
  int ballCount;
  int overs;                  // the most it can last
  int target;                 // 0: first innings, no target
  int otherRuns, otherWickets; // the fielding team's own innings, if played
  const char* result;         // printed when the innings ends
};

#endif
