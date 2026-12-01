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

For input, it is easiest to play it: `nuance --record script.txt <game>` (Linux standalone) writes
what you press as script lines, and Print Screen adds a `shot` line where you are. Paste the input
lines into the spec's `script`, turn the shot lines into `[[shot]]` entries, and generate references
with `--generate --filter <game>`. A recording is made in real time and replayed in emulated time,
so check the first run's screenshots: a few frames of drift can matter in timing-sensitive spots.
