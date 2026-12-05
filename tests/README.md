# Tests

Everything here drives `nuance-cli`, the headless runner (see "Headless runner" in the main README).
Build it with `-DNUANCE_BUILD_CLI=ON`. The tools need Python 3.11 or newer and nothing else.

## Instruction set (ctest)

`instructiontest.cof` runs the `nuontest.s` instruction tests once on the interpreter and then 5000
times more, which is where the JIT compiles them. It shows the result on screen, and
`nuance_test.py instructiontest` reads it from there:

```bash
cd build && ctest --output-on-failure
# or directly
python3 tests/nuance_test.py instructiontest --cli build/nuance-cli            # JIT
python3 tests/nuance_test.py instructiontest --cli build/nuance-cli --no-jit   # interpreter
```

## Games

Games and their screenshots can't go into the repository, so these run against your own copies:
`--games-dir` (or `NUANCE_GAMES_DIR`) points at them. Each game has a spec in `tests/games/*.toml`:

```toml
name = "Tempest 3000"
file = "roms/tempest 3000 (usa, europe).bin"   # relative to the games dir; searched for by name if not there
known_issue = "..."                            # optional: expected to fail, reported as known_issue
options = ["--no-jit"]                         # optional: extra nuance-cli options
tolerance = 0.0                                # optional: allowed mean difference from the references (0..1)
script = """                                   # optional: nuance-cli script lines
660 press START
"""

[[shot]]               # a screenshot, taken at this frame (1/60 s of emulated time)
name = "title"
frame = 1800
not_black = true       # default: the picture must not be (nearly) all black
reference = true       # default: it must match refs/<spec>/<name>.png
```

Runs are deterministic, so on one machine a screenshot matches its reference exactly unless something
changed. Different GPUs or drivers may draw a few pixels differently; raise `tolerance` if needed.

```bash
export NUANCE_GAMES_DIR=~/nuon
python3 tests/nuance_test.py run --generate          # first time: record references (tests/games/refs/)
python3 tests/nuance_test.py run                     # later: check against them
python3 tests/nuance_test.py run --filter tempest    # just some
```

Each run writes `test-results/<timestamp>/` with every screenshot, the logs, `results.json` and an
`index.html` contact sheet. A game's status is one of:

| status | meaning |
|---|---|
| `pass` | ran all frames, every screenshot passed its checks |
| `fail` | a check failed (a `.diff.png` next to the screenshot shows where it differs) |
| `known_issue` | failed, but the spec says it is expected to |
| `unexpected_pass` | has a `known_issue` but passed: time to update the spec |
| `missing` | the game file isn't there |

The references are only as good as the run they were taken from: look at them (the `index.html` of
the `--generate` run) before trusting them.

### How far a game gets

Besides pass/fail, each run records how far a game got on its own, shown in `index.html` and kept in
`results.json` as `reached`:

| reached | meaning |
|---|---|
| `not-loading` | the game didn't load, or crashed before its first screenshot |
| `black-screen` | nothing drawn in any screenshot |
| `boots` | something drawn |
| `title` | a `milestone = "title"` screenshot shows its reference's screen |
| `in-game` | the same for `milestone = "in-game"` (a script has to get the game there) |

A milestone shot is looked for in a window around its frame, as emulation changes can move a game's
screens by some frames without anything being wrong. Title screens scroll and sparkle, so it is not
an exact match either: `similarity`, the share of lit pixels that look the same, has to reach `match`.

```toml
[[shot]]
name = "title"
frame = 1500
milestone = "title"
window = 300                 # default: look from frame - 300 to frame + 300 ...
step = 30                    # ... every 30 frames (default)
match = 0.25                 # default 0.5; lower for screens with a lot moving over them
region = [100, 130, 520, 50] # optional: compare only this part (x, y, width, height of 720x480)
```

Pick a frame in the middle of the time the screen is up, not near the end where the attract mode
takes over: attract modes play differently once timing changes.

## Compatibility pages

Specs also say what the game is, its official status and what people report about it:

```toml
kind = "commercial"          # or "homebrew": which table it is listed in
description = "Jeff Minter's tube shooter, the follow-up to Tempest 2000."
developer = "..."            # optional
year = 2000                  # optional

[official]                   # set by the maintainer only, after playing the game
status = "playable"          # not-loading, black-screen, boots, title, in-game, playable or perfect
version = "0.6.8"
notes = "Shown in the table"

[[report]]                   # anyone: send a pull request that adds one
by = "your GitHub name"
version = "0.6.8"            # the release or commit you played
platform = "Windows x64"     # optional
date = "2026-12-05"          # optional
text = "What happened"
issue = 123                  # optional
```

`report` turns a run into pages for a GitHub wiki: a compatibility table, a page for the release with
what changed since the previous one, and a page per game with its screenshots, history and reports.
The wiki is a git repository; clone it, write into the clone, look at the diff, push:

```bash
git clone git@github.com:<owner>/<repo>.wiki.git wiki
python3 tests/nuance_test.py run --cli build/nuance-cli --out /tmp/run
python3 tests/nuance_test.py report /tmp/run --wiki wiki --release 0.6.8 --commit $(git rev-parse HEAD) \
    --repo-url https://github.com/<owner>/<repo> --spec-url https://github.com/<owner>/<repo>/blob/<branch>/tests/games
git -C wiki add -A && git -C wiki diff --cached --stat
```

Each release's results are kept in the wiki (`releases/<release>.json`), so the next release is
compared against them. Rerunning `report` for the same release replaces its pages and results.

## Comparing two builds

To see what a change does to every game, run both builds with a screenshot every N frames and compare
the two runs frame by frame:

```bash
python3 tests/nuance_test.py run --cli base/nuance-cli --every 300 --out /tmp/base
python3 tests/nuance_test.py run --cli new/nuance-cli  --every 300 --out /tmp/new
python3 tests/nuance_test.py compare /tmp/base /tmp/new    # report in /tmp/new/compare/index.html
```

Since runs are deterministic, any difference comes from the change (or from what it changed about
timing: a JIT fix that makes a block run faster still shifts everything after it).

## Writing a spec

Start from a copy of a similar spec, run it with `--generate --filter <game>` and look at the
screenshots in the run's `index.html`. Move the `[[shot]]` frames to where the game shows what you
want to check, and add `script` lines for the input it takes to get there.
