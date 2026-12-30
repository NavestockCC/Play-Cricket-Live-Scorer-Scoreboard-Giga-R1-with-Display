#!/usr/bin/env python3
"""Turns a Cricsheet match into src/real_match.h, for the simulator to replay.

    python3 make_match.py 1525665.json

Get the JSON file from https://cricsheet.org/downloads/ (its number is the
match's number on Cricinfo). Works for one-innings-a-side matches (ODIs, T20s)
with six-ball overs. Stops, rather than guess, at anything it can't replay.
"""
import json
import pathlib
import sys

HOW = {
    "bowled": "BOWLED", "caught": "CAUGHT",
    "caught and bowled": "CAUGHT_AND_BOWLED", "lbw": "LBW",
    "stumped": "STUMPED", "hit wicket": "HIT_WICKET", "run out": "RUN_OUT",
    "retired out": "OTHER_OUT", "obstructing the field": "OTHER_OUT",
    "hit the ball twice": "OTHER_OUT", "timed out": "OTHER_OUT",
    "handled the ball": "OTHER_OUT",
}
NOT_WICKETS = ("retired hurt", "retired not out")
EXTRAS = ("wides", "noballs", "byes", "legbyes")
MAX_PLAYERS = 16


def quoted(text):
    if not text.isascii():
        sys.exit(f"Name isn't plain ASCII: {text}")
    return json.dumps(text)


def number(player, players):
    """A player's number, adding them (e.g. a substitute) if they're new."""
    if player not in players:
        players.append(player)
    if len(players) > MAX_PLAYERS:
        sys.exit("Too many players on one side.")
    return players.index(player)


def convert_innings(innings, info):
    batting = innings["team"]
    fielding = next(t for t in info["teams"] if t != batting)
    batters, fielders = [], list(info["players"][fielding])
    rows, runs, wickets = [], 0, 0
    overs = innings["overs"]

    for index, over in enumerate(overs):
        legal = 0
        if over["over"] != index:
            sys.exit(f"{batting}: over {index} is missing.")
        for ball in over["deliveries"]:
            extras = ball.get("extras", {})
            if set(extras) - set(EXTRAS):
                sys.exit(f"{batting}, over {index}: can't replay {extras}.")
            striker = number(ball["batter"], batters)
            non_striker = number(ball["non_striker"], batters)
            how, out, fielder = "NOT_OUT", -1, -1
            outs = [w for w in ball.get("wickets", []) if w["kind"] not in NOT_WICKETS]
            if len(outs) > 1:
                sys.exit(f"{batting}, over {index}: two wickets in one ball.")
            for wicket in outs:
                how = HOW[wicket["kind"]]
                out = number(wicket["player_out"], batters)
                names = [f["name"] for f in wicket.get("fielders", []) if "name" in f]
                if names:
                    fielder = number(names[0], fielders)
                wickets += 1
            runs += ball["runs"]["total"]
            legal += not ("wides" in extras or "noballs" in extras)
            rows.append([number(ball["bowler"], fielders), striker, non_striker,
                         ball["runs"]["batter"], *(extras.get(e, 0) for e in EXTRAS),
                         how, out, fielder])
        if legal != 6 and index != len(overs) - 1 or legal > 6:
            sys.exit(f"{batting}: over {index} has {legal} balls.")

    for player in info["players"][batting]:
        number(player, batters)
    return dict(batting=batting, fielding=fielding, batters=batters,
                fielders=fielders, rows=rows, runs=runs, wickets=wickets)


def result_text(outcome):
    if "winner" not in outcome:
        return f"Match over: {outcome.get('result', 'no result')}."
    by = [f"{n} {unit[:-1] if n == 1 else unit}" for unit, n in outcome.get("by", {}).items()]
    method = f" ({outcome['method']})" if "method" in outcome else ""
    return f"{outcome['winner']} won" + (f" by {' and '.join(by)}" if by else "") + method + "."


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    source = pathlib.Path(sys.argv[1])
    match = json.loads(source.read_text())
    info = match["info"]
    played = [i for i in match["innings"] if not i.get("super_over")]
    if len(played) != 2 or info.get("balls_per_over", 6) != 6 or "overs" not in info:
        sys.exit("Only two-innings limited-overs matches with six-ball overs.")

    sides = [convert_innings(i, info) for i in played]
    target = played[1].get("target", {})
    title = f"{info['teams'][0]} v {info['teams'][1]}, {info['match_type']}, " \
            f"{info.get('venue', '')}, {info['dates'][0]}"

    out = [
        "// Made by make_match.py: don't edit.",
        f"// {title}.",
        "//",
        f"// Contains information from Cricsheet (https://cricsheet.org), match {source.stem},",
        "// which is made available under the Open Data Commons Attribution License",
        "// (http://opendatacommons.org/licenses/by/1.0/). Converted to C++ from its JSON.",
        "#ifndef REAL_MATCH_H", "#define REAL_MATCH_H", "", '#include "match.h"', "",
        f"const char REAL_MATCH_TITLE[] = {quoted(title)};", "",
    ]
    for n, side in enumerate(sides, 1):
        for kind in ("batters", "fielders"):
            out.append(f"static const char* const REAL_{kind.upper()}_{n}[] = {{")
            out += [f"  {quoted(p)}," for p in side[kind]] + ["};", ""]
        out.append("// bowler, striker, non-striker, bat runs, wides, no-balls, byes,")
        out.append("// leg byes, how out, who, fielder")
        out.append(f"static const Ball REAL_BALLS_{n}[] = {{")
        out += ["  {" + ", ".join(map(str, row)) + "}," for row in side["rows"]] + ["};", ""]

    out.append("static const Innings REAL_INNINGS[2] = {")
    for n, side in enumerate(sides, 1):
        other = sides[0] if n == 2 else dict(runs=0, wickets=0)
        overs = target.get("overs", info["overs"]) if n == 2 else info["overs"]
        goal = target.get("runs", sides[0]["runs"] + 1) if n == 2 else 0
        text = result_text(info["outcome"]) if n == 2 else "End of the first innings."
        out += [
            f"  {{ {quoted(side['batting'])}, {quoted(side['fielding'])},",
            f"    REAL_BATTERS_{n}, {len(side['batters'])}, REAL_FIELDERS_{n}, {len(side['fielders'])},",
            f"    REAL_BALLS_{n}, {len(side['rows'])}, {overs}, {goal}, {other['runs']}, {other['wickets']},",
            f"    {quoted(text)} }},",
        ]
    out += ["};", "", "#endif", ""]

    target_file = pathlib.Path(__file__).parent / "src" / "real_match.h"
    target_file.write_text("\n".join(out))
    print(title)
    for side in sides:
        print(f"  {side['batting']} {side['runs']}/{side['wickets']}, {len(side['rows'])} deliveries")
    print(f"  {result_text(info['outcome'])}\nWrote {target_file}")


main()
