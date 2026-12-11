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
file = "roms/tempest 3000 (usa, europe).bin"   # relative to the games dir; searched for by name if not there.
                                               # Without one, the game is listed as not tested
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
| `demo-buggy` | it reached its title, but one of its demo loops went wrong or has a known issue |
| `game-loop` | it reached its title and every one of its demo loops played as it should (below) |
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

### Demo loops

Left alone at its title screen, a game plays a demo by itself and comes back to the title. Each
`[[demo]]` gives the frames one of them takes on the reference build, from the first frame after the
title screen gives way to the last before it comes back. Games that play a different demo each time
round get an entry for each:

```toml
[[demo]]
name = "lava race"           # default "demo 1", "demo 2", ...
start = 1664
end = 4975
window = 600                 # default: look for it this many frames earlier or later than the
                             # reference has it (after the shift of the demo before it)
match = 0.3                  # default: share of its frames that must look like the reference's
known_issue = "..."          # optional: recorded and shown, but it doesn't count or fail the run
intro = true                 # optional: an intro played once, not a loop; doesn't count for game-loop
```

The run records the demos with their sound (this needs `ffmpeg`), finds each one in the recording
where it fits the reference recording best, and compares them: the share of frames that look alike,
and how closely the loudness of the sound follows the reference's. A demo counts as played when it
looks like the reference's for `match` of its frames and is not black or standing still for longer
than the reference's. Each demo is also cut out as `<run>/<game>/<name>.mp4`, half size, with sound.
`--generate` records the references (`refs/<game>/<name>.sig` and `.json`); `--no-demo` skips all this.

To find where the demos are, run the game for some minutes with `--shot-every 60` and look at the
pictures, then narrow the frames down: see `--video` and `--wav` in `nuance-cli --help`.

### Movies and their NUON features

The NUON-enhanced DVD movies (`kind = "movie"`) play with a DVD player's firmware ROM, as in
`docs/dvd-player.md`: `--player-rom` (or `NUANCE_PLAYER_ROM`) names it, and without one the movies
are listed as missing. So are discs of other kinds with `player_rom = true`, which only play as a
NUON-enhanced DVD (the Interactive Sampler). Their scripts work the disc with the player's remote, `<frame> remote <key>`
(ENTER, RETURN, UP, DOWN, MENU, ZOOM...), and each `[[feature]]` is a stretch of what the script
brings up, recorded and compared like a demo loop:

```toml
kind = "movie"
options = ["--cycles-per-us", "54"]  # the presentation engine needs the NUON's clock to keep up
timeout = 3600                       # host seconds: movies run at about a quarter of real time
bench = false
script = """
1700 remote DOWN
1820 remote ENTER
"""

[[feature]]
name = "Gamma Zoom"
description = "zooms into the Jet Car's design drawings"   # optional, shown in the table
start = 4700
end = 5300
window = 120                 # default 120: a script brings the feature up, so it moves little
```

A movie's milestones read as its DVD **Menu** (`title`) and **Plays the film** (`in-game`); its
features don't count for a game loop.

## Compatibility pages

Specs also say what the game is, its official status and what people report about it:

```toml
kind = "commercial"          # or "homebrew", "sampler" (demo discs) or "movie": which table it is listed in
description = "Jeff Minter's tube shooter, the follow-up to Tempest 2000."
developer = "..."            # optional
year = 2000                  # optional

[official]                   # set by the maintainer only, after playing the game
status = "playable"          # not-loading, black-screen, boots, title, in-game, playable or perfect
version = "0.6.8"
notes = "Shown in the table"

[[release]]                  # each way the disc or file came out: listed on its page with the known images
name = "Original"
publisher = "Hasbro Interactive"   # optional, and so are year, serial, barcode, version and notes
serial = "11101"

[[release.file]]             # a known image or file of that release, with its hashes
name = "Tempest 3000 (USA, Europe).iso"
size = 743440384
crc32 = "d54d445a"
md5 = "2edceb559f903ce8b65519cfc697b82a"
sha1 = "6afe029177b3c4afeeea294324bc2aaf0f624e48"
source = "Redump 59884"      # optional, and so is url
url = "https://redump.info/disc/59884"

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

Game pages show the screenshots and a still of each demo loop that links to its video. GitHub hands
a wiki's own files out as downloads, so videos kept there don't play in the browser; `--media DIR
--media-url URL` puts them in a GitHub Pages checkout instead (a branch with Pages turned on) and links
them from there.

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

## Performance

`bench` runs each game on its own for the same number of frames (`--frames`, default 1200), a few times
over (`--repeat`, default 3), without GL, and records the median speed, how far apart the runs were and
the most memory the emulator took. Speed is emulated time per second of CPU time, so it doesn't depend
on how long the run waited for anything; 1 is a NUON's own speed. With `--baseline` it compares against
an earlier `bench.json` and exits 1 if a game got more than 5% slower (and more than the noise) or took
more than 10% more memory:

```bash
python3 tests/nuance_test.py bench --cli base/nuance-cli --out /tmp/base-bench
python3 tests/nuance_test.py bench --cli new/nuance-cli --baseline /tmp/base-bench/bench.json
```

Figures only compare between runs on the same machine, with nothing else busy. `report --bench FILE`
(or a `bench.json` in the run directory) adds a Performance page to the wiki, a section on the release
page against the last release measured on the same machine, and a speed column to each game's history.

## Writing a spec

Start from a copy of a similar spec, run it with `--generate --filter <game>` and look at the
screenshots in the run's `index.html`. Move the `[[shot]]` frames to where the game shows what you
want to check, and add `script` lines for the input it takes to get there.

For input, it is easiest to play it: `nuance --record script.txt <game>` (Linux standalone) writes
what you press, buttons and analog stick, as script lines, and Print Screen adds a `shot` line where
you are. Paste the input lines into the spec's `script`, turn the shot lines into `[[shot]]` entries,
and generate references with `--generate --filter <game>`. The standalone records on the same
emulated time as `nuance-cli`, so the run plays exactly what you played, as long as nothing in the
emulator changes its timing; `nuance --play script.txt <game>` shows it.
