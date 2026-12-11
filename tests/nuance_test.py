#!/usr/bin/env python3
"""Test tooling around nuance-cli (see tests/README.md). Standard library only.

  instructiontest  run instructiontest.cof and read pass/fail off its screen
  run              run the game test specs in tests/games/*.toml against a build
  compare          compare two `run` results frame by frame, with an HTML report
  bench            measure how fast each game runs and how much memory it takes, against a baseline
  report           turn a `run` result into compatibility pages for a GitHub wiki
"""
import argparse
import concurrent.futures
import hashlib
import html
import json
import math
import os
import platform
import re
import statistics
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import tomllib
import urllib.parse
import wave
import zlib
from array import array
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
SPEC_DIR = REPO / "tests" / "games"
DEFAULT_REFS = SPEC_DIR / "refs"  # game screenshots are not redistributable: kept out of git

# How far a game gets, worst first. A run can show up to "in-game" by itself; "playable" and "perfect"
# take a person playing the game, so only the maintainer's [official] status uses them.
STATUSES = ["not-loading", "black-screen", "boots", "title", "demo-buggy", "game-loop", "in-game", "playable",
            "perfect"]
STATUS_TEXT = {"not-loading": "Doesn't load", "black-screen": "Black screen", "boots": "Boots", "title": "Title screen",
               "demo-buggy": "Demo loop buggy", "game-loop": "Game loop", "in-game": "In-game",
               "playable": "Playable", "perfect": "Perfect"}
STATUS_ICON = {"not-loading": "🔴", "black-screen": "🔴", "boots": "🟠", "title": "🟡", "demo-buggy": "🟠",
               "game-loop": "🟡", "in-game": "🟡", "playable": "🟢", "perfect": "🟢"}
MILESTONES = ("title", "in-game")
# The compatibility page's tables, by a spec's kind
KINDS = {"commercial": "Commercial games", "homebrew": "Homebrew, demos and tools",
         "sampler": "Demo and sampler discs", "movie": "NUON-enhanced DVD movies"}
BOOT_LIT = 0.002  # a game boots once it draws something: "loading..." on black is about 0.5% lit
MATCH = 0.5  # default similarity() at which a milestone screenshot counts as showing its reference's screen
FEATURE_WINDOW = 120  # default window of a [[feature]]: a script brings it up, so it moves little
# A movie's milestones, as the tables name them: its DVD menu, and the film playing
MOVIE_STATUS_TEXT = {"title": "Menu", "in-game": "Plays the film"}


# --- PNG, enough for what nuance-cli writes (8-bit RGB/RGBA, not interlaced) -----------------------

def read_png(path):
    data = Path(path).read_bytes()
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError(f"{path}: not a PNG")
    pos, idat, width = 8, b"", 0
    while pos < len(data):
        length, kind = struct.unpack(">I4s", data[pos:pos + 8])
        body = data[pos + 8:pos + 8 + length]
        if kind == b"IHDR":
            width, height, depth, color, _, _, interlace = struct.unpack(">IIBBBBB", body)
            if depth != 8 or color not in (2, 6) or interlace:
                raise ValueError(f"{path}: only 8-bit RGB/RGBA, not interlaced")
            bpp = 3 if color == 2 else 4
        elif kind == b"IDAT":
            idat += body
        pos += 12 + length
    raw = zlib.decompress(idat)
    stride = width * bpp
    rows, prev = [], bytearray(stride)
    for y in range(height):
        f = raw[y * (stride + 1)]
        line = bytearray(raw[y * (stride + 1) + 1:(y + 1) * (stride + 1)])
        for i in range(stride if f else 0):  # filter 0 (none) is what nuance-cli writes
            a = line[i - bpp] if i >= bpp else 0
            b = prev[i]
            c = prev[i - bpp] if i >= bpp else 0
            if f == 1:
                line[i] = (line[i] + a) & 0xFF
            elif f == 2:
                line[i] = (line[i] + b) & 0xFF
            elif f == 3:
                line[i] = (line[i] + (a + b) // 2) & 0xFF
            elif f == 4:
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                line[i] = (line[i] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 0xFF
        rows.append(bytes(line) if bpp == 3 else bytes(v for j, v in enumerate(line) if j % 4 != 3))
        prev = line
    return width, height, b"".join(rows)  # RGB


def write_png(path, width, height, rgb):
    def chunk(kind, body):
        return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body))
    raw = b"".join(b"\x00" + rgb[y * width * 3:(y + 1) * width * 3] for y in range(height))
    Path(path).write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
                           + chunk(b"IDAT", zlib.compress(raw, 6)) + chunk(b"IEND", b""))


def downscale(width, height, rgb, factor):
    """Box filter: each output pixel is the mean of a factor x factor block."""
    w, h = width // factor, height // factor
    out = bytearray(w * h * 3)
    n = factor * factor
    for y in range(h):
        rows = [rgb[(y * factor + dy) * width * 3:(y * factor + dy + 1) * width * 3] for dy in range(factor)]
        for x in range(w):
            for c in range(3):
                out[(y * w + x) * 3 + c] = sum(r[(x * factor + dx) * 3 + c] for r in rows for dx in range(factor)) // n
    return w, h, bytes(out)


def lit_fraction(rgb):
    """Share of pixels that are not (nearly) black."""
    n = len(rgb) // 3
    return sum(1 for i in range(0, len(rgb), 3) if rgb[i] + rgb[i + 1] + rgb[i + 2] > 48) / n


def difference(a, b):
    """Mean absolute difference (0..1) and share of pixels that differ at all."""
    if len(a) != len(b):
        return 1.0, 1.0
    total = sum(abs(x - y) for x, y in zip(a, b))
    changed = sum(1 for i in range(0, len(a), 3) if a[i:i + 3] != b[i:i + 3])
    return total / (len(a) * 255), changed / (len(a) // 3)


def similarity(a, b, width, region=None):
    """Whether two pictures show the same screen, 0..1: the share of pixels, among those lit in either, that
    are close in both. Title screens scroll and sparkle, so this is far from 1 even when the screen is right;
    other screens, or other games, come out much lower. Looks at every other pixel of every other row."""
    if len(a) != len(b):
        return 0.0
    x0, y0, w, h = region or (0, 0, width, len(a) // (3 * width))
    lit = same = 0
    for y in range(y0, y0 + h, 2):
        for o in range((y * width + x0) * 3, (y * width + x0 + w) * 3, 6):
            ra, ga, ba, rb, gb, bb = a[o], a[o + 1], a[o + 2], b[o], b[o + 1], b[o + 2]
            if ra + ga + ba <= 48 and rb + gb + bb <= 48:
                continue
            lit += 1
            if abs(ra - rb) <= 40 and abs(ga - gb) <= 40 and abs(ba - bb) <= 40:
                same += 1
    return same / lit if lit else 1.0


def diff_image(a, b):
    return bytes(min(255, abs(x - y) * 4) for x, y in zip(a, b))


# --- running nuance-cli ----------------------------------------------------------------------------

def find_cli(arg):
    for c in ([arg] if arg else []) + [os.environ.get("NUANCE_CLI", "")] + \
             [str(p / "nuance-cli") for p in sorted(REPO.glob("build*"))]:
        if c and Path(c).is_file() and os.access(c, os.X_OK):
            return str(Path(c).resolve())
    sys.exit("nuance-cli not found: build with -DNUANCE_BUILD_CLI=ON, or pass --cli / set NUANCE_CLI")


def run_cli(cli, game, out_dir, frames, script=None, extra=(), timeout=None):
    out_dir.mkdir(parents=True, exist_ok=True)
    cmd = [cli, "--frames", str(frames), "--out", str(out_dir), "--report", str(out_dir / "report.json"),
           "--kprintf", str(out_dir / "kprintf.log")]
    if script:
        cmd += ["--script", str(script)]
    if timeout:
        cmd += ["--timeout", str(timeout)]
    cmd += list(extra) + [str(game)]
    start = time.time()
    with open(out_dir / "stderr.log", "w") as err:
        proc = subprocess.run(cmd, stdout=subprocess.DEVNULL, stderr=err)
    report = {}
    if (out_dir / "report.json").exists():
        report = json.loads((out_dir / "report.json").read_text())
    report["exit_code"] = proc.returncode
    report["wall"] = round(time.time() - start, 1)
    return report


# --- instructiontest -------------------------------------------------------------------------------

def cmd_instructiontest(args):
    """instructiontest.cof shows its result on screen: a red line on failure, the green
    'all compiler instruction test iterations passed' line on success"""
    cli = find_cli(args.cli)
    out = Path(args.out or tempfile.mkdtemp(prefix="nuance-instructiontest-"))
    extra = ["--no-jit"] if args.no_jit else []
    report = run_cli(cli, REPO / "instructiontest.cof", out, args.frames, extra=extra + ["--shot-every", str(args.frames)])
    shot = out / f"frame_{args.frames:06d}.png"
    if not shot.exists():
        print(f"FAIL: no screenshot (exit code {report['exit_code']}, see {out}/stderr.log)")
        return 1
    w, h, rgb = read_png(shot)
    def count(y0, y1, test):
        return sum(1 for y in range(y0, y1) for x in range(w)
                   if test(*rgb[(y * w + x) * 3:(y * w + x) * 3 + 3]))
    red = count(0, h, lambda r, g, b: r > 180 and g < 80 and b < 80)
    passed = count(150, 170, lambda r, g, b: g > 150 and r < 100 and b < 100)
    mode = "interpreter" if args.no_jit else "jit"
    if red > 50:
        print(f"FAIL ({mode}): a test failed, see {shot}")
        return 1
    if passed < 200:
        print(f"FAIL ({mode}): did not finish in {args.frames} frames, see {shot}")
        return 1
    print(f"PASS ({mode}): all instruction tests passed")
    if not args.out:
        shutil.rmtree(out)  # kept on failure, for the screenshot
    return 0


# --- game specs ------------------------------------------------------------------------------------

def load_specs(pattern):
    specs = []
    for f in sorted(SPEC_DIR.glob("*.toml")):
        spec = tomllib.loads(f.read_text())
        spec["id"] = f.stem
        check_spec(f, spec)
        if not pattern or re.search(pattern, f.stem + " " + spec.get("name", ""), re.I):
            specs.append(spec)
    return specs


def check_spec(path, spec):
    """The fields people edit by hand: catch typos before they reach a run or the wiki."""
    problems = []
    official = spec.get("official", {})
    if spec.get("kind", "homebrew") not in KINDS:
        problems.append(f"kind must be one of {', '.join(KINDS)}")
    if official and official.get("status") not in STATUSES:
        problems.append(f"official.status must be one of {', '.join(STATUSES)}")
    for r in spec.get("report", []):
        missing = [k for k in ("by", "version", "text") if k not in r]
        if missing:
            problems.append(f"a [[report]] lacks {', '.join(missing)}")
    for d in spec_demos(spec):
        if not (isinstance(d.get("start"), int) and isinstance(d.get("end"), int) and d["start"] < d["end"]):
            problems.append(f"demo {d['name']}: needs start and end frames, start first")
    for r in spec.get("release", []):
        if not r.get("name"):
            problems.append("a [[release]] lacks a name")
        for f in r.get("file", []):
            missing = [k for k in ("name", "size", "crc32", "md5", "sha1") if k not in f]
            if missing:
                problems.append(f"release {r.get('name')}: a file lacks {', '.join(missing)}")
    for s in spec.get("shot", []):
        if s.get("milestone") and s["milestone"] not in MILESTONES:
            problems.append(f"shot {s.get('name')}: milestone must be one of {', '.join(MILESTONES)}")
    if problems:
        sys.exit(f"{path}: " + "; ".join(problems))


def uses_player(spec):
    """Movies, and discs that only play as a NUON-enhanced DVD (player_rom = true), run the player's firmware"""
    return spec.get("kind") == "movie" or spec.get("player_rom", False)


def window_frames(shot):
    """Frames at which a milestone shot is looked for, nearest to its own frame first. Emulation changes
    can move a game's screens by some frames without anything being wrong."""
    if not shot.get("milestone"):
        return [shot["frame"]]
    w, step = shot.get("window", 300), shot.get("step", 30)
    frames = {f for f in range(shot["frame"] - w, shot["frame"] + w + 1, step) if f > 0} | {shot["frame"]}
    return sorted(frames, key=lambda f: (abs(f - shot["frame"]), f))


def shot_file(out, shot, frame):
    return out / (f"{shot['name']}.png" if frame == shot["frame"] else f"{shot['name']}.w{frame:06d}.png")


def locate_game(games_dir, rel):
    p = games_dir / rel
    if p.exists():
        return p
    hits = list(games_dir.rglob(Path(rel).name))
    return hits[0] if hits else None


def run_spec(spec, cli, games_dir, refs_dir, out_root, generate, every, timeout, with_demo=True, cli_args=(),
             player_rom=None):
    out = out_root / spec["id"]
    res = {"id": spec["id"], "name": spec.get("name", spec["id"]), "known_issue": spec.get("known_issue"),
           "checks": [], "status": "pass"}
    if not spec.get("file"):
        res["status"], res["error"] = "missing", "no disc image to test yet"
        return res
    game = locate_game(games_dir, spec["file"])
    if not game:
        res["status"], res["error"] = "missing", f"{spec['file']} not found under {games_dir}"
        return res
    if uses_player(spec) and not player_rom:
        res["status"], res["error"] = "missing", "no DVD player firmware ROM (--player-rom or $NUANCE_PLAYER_ROM)"
        return res
    out.mkdir(parents=True, exist_ok=True)
    if game.suffix.lower() == ".bin":  # disc images named .bin: the loader only recognises .iso by name
        link = out / (spec["id"] + ".iso")
        if link.is_symlink() or link.exists():
            link.unlink()
        link.symlink_to(game)
        game = link
    shots = spec.get("shot", [])
    frames = max([spec.get("frames", 0)] + [f for s in shots for f in window_frames(s)])
    script = out / "script.txt"
    script.write_text(spec.get("script", "") + "\n" + "".join(
        f"{f} shot {shot_file(out, s, f).stem}\n" for s in shots for f in sorted(window_frames(s))))
    extra = ["--shot-every", str(every)] if every else []
    extra += spec.get("options", []) + list(cli_args)
    if uses_player(spec):
        extra += ["--player-rom", str(player_rom)]
    ff = None
    demos = spec_demos(spec) if with_demo else []
    if demos:
        frames = max(frames, demo_capture_range(demos)[1])
        demo_extra, ff = start_demo_capture(out, demos)
        if demo_extra is None:
            res["demo_error"], ff = ff, None
        else:
            extra += demo_extra
    # long demo runs; a spec's timeout for those that run much slower than real time (movies)
    report = run_cli(cli, game, out, frames, script, extra, timeout and max(timeout, frames / 15, spec.get("timeout", 0)))
    if ff:
        finish_demo_capture(out, ff)
    res["report"] = {k: report.get(k) for k in ("result", "frames", "video_fields", "audio_frames", "exit_code", "wall",
                                                "perf")}
    if report.get("result") not in ("done", None) or report["exit_code"] not in (0,):
        res["status"] = "fail"
        code = report["exit_code"]
        res["error"] = f"crashed (signal {-code})" if code < 0 else \
            f"run ended with {report.get('result') or 'no report'} (exit code {code})"
    reached = "black-screen"
    for s in shots:
        check = {"name": s["name"], "frame": s["frame"], "file": str(out / (s["name"] + ".png")), "problems": []}
        f = Path(check["file"])
        if not f.exists():
            check["problems"].append("no screenshot")
        else:
            w, h, rgb = read_png(f)
            lit = lit_fraction(rgb)
            check["lit"] = round(lit, 4)
            if lit >= BOOT_LIT:
                reached = max(reached, "boots", key=STATUSES.index)
            if s.get("not_black", True) and lit < s.get("min_lit", 0.01):
                check["problems"].append(f"black screen ({lit:.1%} lit)")
            if s.get("reference", True):
                ref = refs_dir / spec["id"] / (s["name"] + ".png")
                check["reference"] = str(ref)
                if generate:
                    ref.parent.mkdir(parents=True, exist_ok=True)
                    ref.write_bytes(f.read_bytes())
                elif not ref.exists():
                    check["problems"].append("no reference image (run with --generate)")
                else:
                    rw, rh, rrgb = read_png(ref)
                    mean, changed = difference(rgb, rrgb)
                    check["difference"] = round(mean, 5)
                    if mean > s.get("tolerance", spec.get("tolerance", 0.0)):
                        check["problems"].append(f"differs from reference ({mean:.2%} mean, {changed:.1%} of pixels)")
                        if rw == w and rh == h:
                            write_png(out / (s["name"] + ".diff.png"), w, h, diff_image(rgb, rrgb))
                    if s.get("milestone"):
                        check["milestone"] = find_milestone(out, s, rrgb, rw, s.get("match", MATCH))
                        if check["milestone"]["reached"]:
                            reached = max(reached, s["milestone"], key=STATUSES.index)
        if check["problems"]:
            res["status"] = "fail"
        res["checks"].append(check)
    if ff and reached != "black-screen":
        res["demos"] = check_demos(spec, out, refs_dir, generate)
        res["reached_screens"] = reached
        reached = with_demos(reached, res["demos"], spec)
        if any(d["problems"] and not d.get("known_issue") for d in res["demos"]) and not generate:
            res["status"] = "fail"
    took_shots = any(Path(c["file"]).exists() for c in res["checks"])
    res["reached"] = reached if took_shots and report.get("result") != "load_failed" else "not-loading"
    if res["known_issue"]:
        res["status"] = {"fail": "known_issue", "pass": "unexpected_pass"}.get(res["status"], res["status"])
    return res


def find_milestone(out, shot, ref_rgb, width, match):
    """The window frame that looks most like the reference, and whether it is close enough."""
    best_frame, best = None, None
    for frame in window_frames(shot):
        f = shot_file(out, shot, frame)
        if not f.exists():
            continue
        sim = similarity(read_png(f)[2], ref_rgb, width, shot.get("region"))
        if best is None or sim > best:
            best_frame, best = frame, sim
        if sim >= match:
            break
    return {"name": shot["milestone"], "reached": best is not None and best >= match, "frame": best_frame,
            "file": str(shot_file(out, shot, best_frame)) if best_frame else None,
            "similarity": None if best is None else round(best, 3)}


# --- demo loops: recorded with sound, lined up with the reference recordings and compared ----------
#
# A spec's [[demo]] entries give the frames each attract-mode demo starts and ends at on the reference
# build: from the first frame after the title screen gives way to the last before it comes back.
# Games that play a different demo each time round have an entry for each. The run records from
# `window` frames before the first to well after the last, as timing changes move them, and looks for
# each demo where the one before it was found;
# ffmpeg encodes the frames and writes a 32x24 grey signature of each, which is what the comparison
# uses. The sound comes from nuance-cli's --wav, on the same time line as the frames.

SIG_W, SIG_H = 32, 24
SIG = SIG_W * SIG_H


def spec_demos(spec):
    """What a run records and compares with the reference recording: the [[demo]] loops a game plays
    by itself, then the [[feature]]s the spec's script brings up (a movie's NUON features)."""
    def entries(key):
        e = spec.get(key, [])
        return [e] if isinstance(e, dict) else e
    return [dict(d, name=d.get("name", f"demo {n + 1}")) for n, d in enumerate(entries("demo"))] + \
        [dict(f, name=f.get("name", f"feature {n + 1}"), feature=True, window=f.get("window", FEATURE_WINDOW))
         for n, f in enumerate(entries("feature"))]


def game_loops(demos):
    """The demos that make a game's game-loop status: not an intro, not a scripted feature."""
    return [d for d in demos if not d.get("intro") and not d.get("feature")]


def demo_file(demo):
    return re.sub(r"[^a-z0-9]+", "-", demo["name"].lower()).strip("-")


def demo_capture_range(demos):
    return (max(1, min(d["start"] - d.get("window", 600) for d in demos)),
            max(d["end"] + 2 * d.get("window", 600) for d in demos))


def start_demo_capture(out, demos):
    """Make the pipe nuance-cli writes the frames to, and the ffmpeg that reads it. Returns
    (extra nuance-cli options, ffmpeg process) or (None, reason)."""
    if not shutil.which("ffmpeg"):
        return None, "ffmpeg not found"
    first, last = demo_capture_range(demos)
    fifo = out / "demo.fifo"
    if fifo.exists():
        fifo.unlink()
    os.mkfifo(fifo)
    ff = subprocess.Popen(
        ["ffmpeg", "-y", "-hide_banner", "-loglevel", "error", "-f", "rawvideo", "-pix_fmt", "rgb24",
         "-s", "720x480", "-r", "60", "-i", str(fifo), "-filter_complex",
         f"[0:v]split=2[v][s];[s]scale={SIG_W}:{SIG_H}:flags=area,format=gray[g]",
         "-map", "[v]", "-c:v", "libopenh264", "-b:v", "6M", str(out / "demo-capture.mp4"),
         "-map", "[g]", "-f", "rawvideo", str(out / "demo-capture.sig")],
        stdout=subprocess.DEVNULL, stderr=open(out / "ffmpeg.log", "w"))
    return ["--wav", str(out / "audio.wav"), "--video", str(fifo), "--video-from", str(first),
            "--video-to", str(last)], ff


def finish_demo_capture(out, ff):
    """nuance-cli has exited; if it never opened the pipe (the game didn't load), ffmpeg still waits."""
    try:
        ff.wait(timeout=30)
    except subprocess.TimeoutExpired:
        try:
            os.close(os.open(out / "demo.fifo", os.O_WRONLY | os.O_NONBLOCK))
            ff.wait(timeout=30)
        except (OSError, subprocess.TimeoutExpired):
            ff.kill()
            ff.wait()
    (out / "demo.fifo").unlink(missing_ok=True)


def read_sigs(path):
    data = Path(path).read_bytes() if Path(path).exists() else b""
    return [data[i:i + SIG] for i in range(0, len(data) - SIG + 1, SIG)]


def sig_difference(a, b):
    return sum(abs(x - y) for x, y in zip(a, b)) / (SIG * 255)


def audio_envelope(wav_path, first_frame, count):
    """Loudness per frame (1/60 s), in dB, from `first_frame` on; None without audio."""
    try:
        w = wave.open(str(wav_path))
    except (OSError, wave.Error, EOFError):
        return None
    rate = w.getframerate()
    w.setpos(min(w.getnframes(), int(first_frame * rate / 60)))
    samples = array("h", w.readframes(int(count * rate / 60) + rate))
    w.close()
    if sys.byteorder == "big":
        samples.byteswap()
    env = []
    for j in range(count):
        a, b = int(j * rate / 60) * 2, int((j + 1) * rate / 60) * 2
        chunk = samples[a:b:4]  # every other stereo frame, left channel: plenty for loudness
        power = sum(v * v for v in chunk) / len(chunk) if len(chunk) else 0
        env.append(round(10 * math.log10(power + 1), 2))
    return env


def correlation(a, b):
    n = min(len(a), len(b))
    if n < 2:
        return None
    a, b = a[:n], b[:n]
    ma, mb = sum(a) / n, sum(b) / n
    va = sum((x - ma) ** 2 for x in a)
    vb = sum((y - mb) ** 2 for y in b)
    if va == 0 or vb == 0:
        return 1.0 if va == vb else 0.0
    return sum((x - ma) * (y - mb) for x, y in zip(a, b)) / math.sqrt(va * vb)


def align(cand, ref):
    """The offset into `cand` at which `ref` fits best: a coarse search on brightness, then the
    best few offsets on the whole signatures."""
    if not ref or len(cand) < len(ref):
        return None
    bc = [sum(f) for f in cand]
    br = [sum(f) for f in ref]
    step = max(1, len(ref) // 600)
    costs = sorted((sum(abs(bc[o + i] - br[i]) for i in range(0, len(ref), step)), o)
                   for o in range(len(cand) - len(ref) + 1))
    step = max(1, len(ref) // 300)
    return min((sum(sig_difference(cand[o + i], ref[i]) for i in range(0, len(ref), step)), o)
               for _, o in costs[:8])[1]


def longest_run(flags):
    best = run = 0
    for f in flags:
        run = run + 1 if f else 0
        best = max(best, run)
    return best


def demo_stats(sigs):
    """What the game did during the demo: how long it showed black, how long the picture stood still."""
    black = [sum(f) < SIG * 4 for f in sigs]
    still = [sig_difference(a, b) < 0.002 for a, b in zip(sigs, sigs[1:])]
    return {"black_run": longest_run(black), "still_run": longest_run(still)}


def write_demo_clip(out, index, frame, length, dest):
    """One demo alone, at half size, with its sound: what the wiki links to. `index` is where it starts
    in the recording, `frame` the frame number that is, which places it in the sound."""
    cmd = ["ffmpeg", "-y", "-hide_banner", "-loglevel", "error", "-ss", f"{index / 60:.4f}",
           "-i", str(out / "demo-capture.mp4"), "-ss", f"{frame / 60:.4f}", "-i", str(out / "audio.wav"),
           "-t", f"{length / 60:.4f}", "-map", "0:v", "-map", "1:a", "-vf", "scale=360:240",
           "-c:v", "libopenh264", "-b:v", "700k", "-c:a", "aac", "-b:a", "96k", "-movflags", "+faststart", str(dest)]
    return subprocess.run(cmd, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL).returncode == 0


def check_demo(spec, demo, sigs, capture_first, out, refs_dir, generate, shift=0):
    """Line one demo up with its reference, `shift` frames from where the reference has it, and compare
    them. The demo counts as played when it is not black or standing still for longer than the
    reference's, and at least `match` of its frames look like the reference's."""
    w = demo.get("window", 600)
    win_first = max(capture_first, demo["start"] + shift - w)
    win_last = demo["end"] + shift + w
    base = win_first - capture_first
    cand = sigs[base:base + win_last - win_first + 1]
    length = demo["end"] - demo["start"] + 1
    res = {"name": demo["name"], "start": demo["start"], "end": demo["end"], "problems": []}
    if demo.get("feature"):
        res["feature"] = True
    ref_sig = refs_dir / spec["id"] / f"{demo_file(demo)}.sig"
    ref_json = ref_sig.with_suffix(".json")
    if generate:
        offset = demo["start"] - win_first
        ref_sigs = cand[offset:offset + length]
        if len(ref_sigs) == length:
            ref_sig.parent.mkdir(parents=True, exist_ok=True)
            ref_sig.write_bytes(b"".join(ref_sigs))
            ref_json.write_text(json.dumps({"start": demo["start"], "end": demo["end"], "stats": demo_stats(ref_sigs),
                                            "audio": audio_envelope(out / "audio.wav", demo["start"], length)}))
    else:
        ref_sigs = read_sigs(ref_sig)
        if not ref_sigs:
            res["problems"].append(f"{demo['name']}: no reference (run with --generate)")
            return res
        offset = align(cand, ref_sigs)
    if offset is None or offset + length > len(cand):
        res["problems"].append(f"{demo['name']}: recorded {len(cand)} frames, too few")
        return res
    mine = cand[offset:offset + length]
    frame = win_first + offset
    ref_meta = json.loads(ref_json.read_text()) if ref_json.exists() else {}
    stats = demo_stats(mine)
    ref_stats = ref_meta.get("stats", stats)
    res.update(stats)
    res["moved"] = frame - demo["start"]  # frames later (or earlier) than on the reference
    same = [sig_difference(a, b) <= 0.04 for a, b in zip(mine[::2], ref_sigs[::2])]
    res["video_match"] = round(sum(same) / len(same), 3) if same else 0.0
    env = audio_envelope(out / "audio.wav", frame, length)
    ref_env = ref_meta.get("audio")
    if env and ref_env:
        # sound can sit a little apart from the picture: try a few frames either way
        res["audio_match"] = round(max(correlation(env[max(0, d):], ref_env[max(0, -d):]) or 0
                                       for d in range(-6, 7)), 3)
        res["audio_level"] = round(sum(env) / len(env) - sum(ref_env) / len(ref_env), 1)
    if stats["black_run"] > ref_stats["black_run"] + 60:
        res["problems"].append(f"{demo['name']}: black for {stats['black_run'] / 60:.1f} s")
    if stats["still_run"] > ref_stats["still_run"] + 120:
        res["problems"].append(f"{demo['name']}: the picture stood still for {stats['still_run'] / 60:.1f} s")
    if res["video_match"] < demo.get("match", 0.3):
        res["problems"].append(f"{demo['name']}: looks different, {res['video_match']:.0%} of frames alike")
    if demo.get("known_issue"):
        res["known_issue"] = demo["known_issue"]
    res["reached"] = not res["problems"] and not demo.get("known_issue")
    clip = out / f"{demo_file(demo)}.mp4"
    if write_demo_clip(out, frame - capture_first, frame, length, clip):
        res["clip"] = str(clip)
    return res


def with_demos(reached, demos, spec):
    """How far a game got, counting its demo loops: game-loop when every one played as it should,
    demo-buggy when one of them has a problem or a known issue. Only for a game that reached its title;
    an intro doesn't count."""
    loops = [d for d, sd in zip(demos or [], spec_demos(spec)) if not sd.get("intro") and not sd.get("feature")]
    if not loops or STATUSES.index(reached) < STATUSES.index("title"):
        return reached
    return "game-loop" if all(d.get("reached") for d in loops) else "demo-buggy"


def check_demos(spec, out, refs_dir, generate):
    demos = spec_demos(spec)
    sigs = read_sigs(out / "demo-capture.sig")
    first, _ = demo_capture_range(demos)
    results, shift = [], 0
    for d in demos:
        results.append(check_demo(spec, d, sigs, first, out, refs_dir, generate, shift))
        shift = results[-1].get("moved", shift)  # an earlier demo running longer moves all after it
    return results


STATUS_COLOR = {"pass": "#2e7d32", "fail": "#c62828", "known_issue": "#9e9e9e", "unexpected_pass": "#ef6c00",
                "missing": "#6d4c41"}


def write_run_report(out_root, results, title):
    rows = []
    for r in results:
        cells = "".join(
            f'<td><a href="{html.escape(os.path.relpath(c["file"], out_root))}">'
            f'<img src="{html.escape(os.path.relpath(c["file"], out_root))}" width="240"></a><br>'
            f'{html.escape(c["name"])} @{c["frame"]}<br><small>{html.escape("; ".join(c["problems"]) or "ok")}</small></td>'
            for c in r["checks"])
        note = html.escape(r.get("error") or r.get("known_issue") or "")
        wall = r.get("report", {}).get("wall", "")
        reached = STATUS_TEXT.get(r.get("reached"), "")
        rows.append(f'<tr><td><b>{html.escape(r["name"])}</b><br><span style="color:{STATUS_COLOR.get(r["status"])}">'
                    f'{r["status"]}</span><br>{reached}<br><small>{note}</small><br><small>{wall}s</small></td>{cells}</tr>')
    (out_root / "index.html").write_text(
        f"<!doctype html><meta charset=utf-8><title>{html.escape(title)}</title>"
        f"<style>body{{font-family:sans-serif}} td{{vertical-align:top;padding:4px}} img{{image-rendering:pixelated}}</style>"
        f"<h1>{html.escape(title)}</h1><table>{''.join(rows)}</table>")


def cmd_run(args):
    cli = find_cli(args.cli)
    games_dir = Path(args.games_dir or os.environ.get("NUANCE_GAMES_DIR", "")).expanduser()
    if not games_dir.is_dir():
        sys.exit("where are the games? pass --games-dir or set NUANCE_GAMES_DIR")
    refs_dir = Path(args.refs or os.environ.get("NUANCE_TEST_REFS", DEFAULT_REFS)).expanduser()
    out_root = Path(args.out or REPO / "test-results" / time.strftime("%Y%m%d-%H%M%S")).resolve()
    out_root.mkdir(parents=True, exist_ok=True)
    specs = load_specs(args.filter)
    player_rom = args.player_rom or os.environ.get("NUANCE_PLAYER_ROM")
    player_rom = Path(player_rom).expanduser().resolve() if player_rom else None
    print(f"{len(specs)} specs, {cli}, results in {out_root}", flush=True)
    with concurrent.futures.ThreadPoolExecutor(args.jobs) as ex:
        futures = [ex.submit(run_spec, s, cli, games_dir, refs_dir, out_root, args.generate, args.every, args.timeout,
                             not args.no_demo, args.cli_args.split(), player_rom) for s in specs]
        results = []
        for f in futures:
            r = f.result()
            results.append(r)
            problems = "; ".join([p for c in r["checks"] for p in c["problems"]] +
                                 [p for d in r.get("demos", []) for p in d["problems"]]) or r.get("error", "")
            print(f"  {r['status']:16s} {r.get('reached', ''):13s} {r['name']}  {problems}", flush=True)
    (out_root / "results.json").write_text(json.dumps(results, indent=1))
    write_run_report(out_root, results, f"nuance-cli game tests {out_root.name}")
    counts = {}
    for r in results:
        counts[r["status"]] = counts.get(r["status"], 0) + 1
    print(" ".join(f"{k}={v}" for k, v in sorted(counts.items())) + f"\nreport: {out_root / 'index.html'}")
    return 1 if counts.get("fail") or counts.get("unexpected_pass") else 0


# --- compare two runs ------------------------------------------------------------------------------

def cmd_compare(args):
    a_root, b_root = Path(args.a).resolve(), Path(args.b).resolve()
    out = Path(args.out or b_root / "compare").resolve()
    out.mkdir(parents=True, exist_ok=True)
    rows, differing, missing = [], 0, 0
    for a in sorted(a_root.glob("*/*.png")):
        if a.name.endswith(".diff.png"):
            continue
        rel = a.relative_to(a_root)
        b = b_root / rel
        if not b.exists():
            missing += 1
            rows.append(f"<tr><td>{html.escape(str(rel))}</td><td colspan=3>missing in B</td></tr>")
            continue
        if hashlib.sha1(a.read_bytes()).digest() == hashlib.sha1(b.read_bytes()).digest():
            continue
        wa, ha, ra = read_png(a)
        wb, hb, rb = read_png(b)
        mean, changed = difference(ra, rb)
        differing += 1
        d = out / (str(rel).replace("/", "__") + ".diff.png")
        if (wa, ha) == (wb, hb):
            write_png(d, wa, ha, diff_image(ra, rb))
        rows.append(f"<tr><td>{html.escape(str(rel))}<br><small>{mean:.2%} mean, {changed:.1%} of pixels</small></td>"
                    f'<td><img src="{html.escape(os.path.relpath(a, out))}" width="360"></td>'
                    f'<td><img src="{html.escape(os.path.relpath(b, out))}" width="360"></td>'
                    f'<td><img src="{html.escape(os.path.relpath(d, out))}" width="360"></td></tr>')
    (out / "index.html").write_text(
        f"<!doctype html><meta charset=utf-8><title>compare</title><style>body{{font-family:sans-serif}} td{{vertical-align:top}}</style>"
        f"<h1>{differing} differing, {missing} missing</h1><p>A: {html.escape(str(a_root))}<br>B: {html.escape(str(b_root))}</p>"
        f"<table><tr><th>frame</th><th>A</th><th>B</th><th>difference x4</th></tr>{''.join(rows)}</table>")
    print(f"{differing} frames differ, {missing} missing in B\nreport: {out / 'index.html'}")
    return 1 if differing or missing else 0


# --- performance ----------------------------------------------------------------------------------
#
# Each game runs on its own, the same number of frames, a few times over and without GL (whose driver
# would add a couple of hundred MB of its own). nuance-cli measures the CPU time its emulation took
# and the most memory it had. Speed is emulated seconds per CPU second, so a NUON's own speed is 1 and
# higher is better. The median of the runs counts; their spread (median distance from it) says how much
# of a change is noise. Figures only compare between runs on the same machine.

BENCH_SLOWER = 0.05   # flagged when a game is this much slower ...
BENCH_MEMORY = 0.10   # ... or takes this much more memory than in the baseline


def bench_host():
    cpu = next((l.split(":", 1)[1].strip() for l in Path("/proc/cpuinfo").read_text().splitlines()
                if l.startswith("model name")), platform.processor()) if Path("/proc/cpuinfo").exists() \
        else platform.processor()
    return f"{cpu}, {platform.system()} {platform.release()}"


def bench_game(spec, cli, games_dir, out, frames, repeat, cli_args=()):
    game = locate_game(games_dir, spec["file"])
    if not game:
        return {"name": spec.get("name", spec["id"]), "result": "missing"}
    out.mkdir(parents=True, exist_ok=True)
    if game.suffix.lower() == ".bin":
        link = out / (spec["id"] + ".iso")
        if link.is_symlink() or link.exists():
            link.unlink()
        link.symlink_to(game)
        game = link
    script = None
    if spec.get("script"):  # the input the game gets in its test run, so it does the same here
        script = out / "script.txt"
        script.write_text(spec["script"] + "\n")
    runs = []
    for n in range(repeat):
        report = run_cli(cli, game, out / f"run{n + 1}", frames, script,
                         ["--no-video"] + spec.get("options", []) + list(cli_args))
        if report.get("result") != "done" or not report.get("perf"):
            return {"name": spec.get("name", spec["id"]), "result": report.get("result") or f"exit {report['exit_code']}"}
        runs.append(report["perf"])
    speeds = [r["speed"] for r in runs]
    speed = statistics.median(speeds)
    # spread: the runs' median distance from the median, which one run slowed down by something else on
    # the machine hardly moves
    return {"name": spec.get("name", spec["id"]), "result": "done", "frames": frames, "runs": len(runs),
            "speed": round(speed, 4), "spread": round(statistics.median(abs(v - speed) for v in speeds) / speed, 4),
            "cpu_seconds": round(statistics.median(r["emulation_cpu_seconds"] for r in runs), 3),
            "max_rss_kb": max(r["max_rss_kb"] for r in runs)}


def bench_changes(now, before, slower=BENCH_SLOWER, memory=BENCH_MEMORY):
    """{game id: (speed change, memory change, flags)} for the games measured in both. A slowdown counts
    when it is more than `slower` and more than twice the two measurements' spreads together."""
    out = {}
    for i, g in now.get("games", {}).items():
        b = before.get("games", {}).get(i)
        if g.get("result", "done") != "done" or not b or b.get("result", "done") != "done":  # releases keep only done ones
            continue
        speed = g["speed"] / b["speed"] - 1
        mem = g["max_rss_kb"] / b["max_rss_kb"] - 1
        flags = []
        if -speed > max(slower, 2 * (g["spread"] + b["spread"])):
            flags.append("slower")
        if mem > memory:
            flags.append("more memory")
        out[i] = (speed, mem, flags)
    return out


def cmd_bench(args):
    cli = find_cli(args.cli)
    games_dir = Path(args.games_dir or os.environ.get("NUANCE_GAMES_DIR", "")).expanduser()
    if not games_dir.is_dir():
        sys.exit("where are the games? pass --games-dir or set NUANCE_GAMES_DIR")
    out_root = Path(args.out or REPO / "test-results" / ("bench-" + time.strftime("%Y%m%d-%H%M%S"))).resolve()
    out_root.mkdir(parents=True, exist_ok=True)
    specs = [s for s in load_specs(args.filter) if s.get("bench", True)]
    baseline = json.loads(Path(args.baseline).read_text()) if args.baseline else None
    result = {"cli": cli, "host": bench_host(), "date": time.strftime("%Y-%m-%d"), "frames": args.frames,
              "repeat": args.repeat, "games": {}}
    print(f"{len(specs)} games, {args.frames} frames x {args.repeat}, {cli}, results in {out_root}", flush=True)
    if baseline and baseline.get("host") != result["host"]:
        print(f"note: the baseline was measured on another machine ({baseline.get('host')})")
    for s in specs:
        g = bench_game(s, cli, games_dir, out_root / s["id"], args.frames, args.repeat, args.cli_args.split())
        result["games"][s["id"]] = g
        if g["result"] == "done":
            print(f"  {g['speed']:6.3f}x  ±{g['spread']:5.1%}  {g['max_rss_kb'] / 1024:6.0f} MB  {g['name']}", flush=True)
        else:
            print(f"  {'-':>7s}  {g['result']:>14s}  {g['name']}", flush=True)
    (out_root / "bench.json").write_text(json.dumps(result, indent=1) + "\n")
    print(f"wrote {out_root / 'bench.json'}")
    if not baseline:
        return 0
    changes = bench_changes(result, baseline, args.slower, args.memory)
    flagged = {i: c for i, c in changes.items() if c[2]}
    for i, (speed, mem, flags) in sorted(changes.items(), key=lambda kv: kv[1][0]):
        print(f"  {speed:+7.1%} speed  {mem:+7.1%} memory  {result['games'][i]['name']}"
              + (f"  <- {', '.join(flags)}" if flags else ""))
    if changes:
        print(f"overall speed {geomean(1 + c[0] for c in changes.values()) - 1:+.1%} against the baseline")
    print(f"{len(flagged)} of {len(changes)} games regressed" if flagged else "no regressions")
    return 1 if flagged else 0


def geomean(values):
    values = list(values)
    return math.exp(sum(math.log(v) for v in values) / len(values)) if values else 1.0


# --- compatibility pages for a GitHub wiki ---------------------------------------------------------
#
# The wiki is a git repository (<repo>.wiki.git). `report` writes into a clone of it:
#   releases/<release>.json        what each release reached, kept so later releases compare against it
#   images/<release>/<game>/       the run's screenshots at half size, a thumbnail, the demo loop videos
#   Compatibility.md, Release-<release>.md and a page per game, rewritten each time
# Push the clone yourself after looking at `git diff`.

def page_name(text):
    """A wiki page's file name. GitHub shows it as the page's title with each '-' as a space, so a real
    hyphen becomes a non-breaking one (U+2011), and what a file name can't hold is left out."""
    name = re.sub(r'[\\/:*?"<>|#%]', "", text).replace("-", "\u2011")
    return re.sub(r"\s+", "-", name.strip())


def page_link(text):
    return urllib.parse.quote(page_name(text))


def release_slug(release):
    return re.sub(r"[^A-Za-z0-9.]+", "-", release).strip("-")


def status_text(status, spec=None):
    text = MOVIE_STATUS_TEXT if spec and spec.get("kind") == "movie" else {}
    return f"{STATUS_ICON[status]} {text.get(status, STATUS_TEXT[status])}" if status in STATUS_TEXT \
        else "⚪ Not tested"


def official_text(spec):
    o = spec.get("official")
    return status_text(o["status"], spec) if o else "⚪ Not rated"


def expected_reach(spec):
    """How far a run should get on its own when the game is as good as its official status says: the
    official status, but no further than the furthest the spec can check."""
    o = spec.get("official")
    if not o:
        return None
    checks = [STATUSES.index("boots")] + [STATUSES.index(s["milestone"]) for s in spec.get("shot", [])
                                          if s.get("milestone")]
    if game_loops(spec_demos(spec)):
        checks.append(STATUSES.index("game-loop"))
    return STATUSES[min(STATUSES.index(o["status"]), max(checks))]


def change_text(now, before):
    if before is None:
        return "new"
    if now == before or now not in STATUSES or before not in STATUSES:
        return "" if now == before else f"was {STATUS_TEXT.get(before, 'not tested')}"
    arrow = "▲" if STATUSES.index(now) > STATUSES.index(before) else "▼"
    return f"{arrow} was {STATUS_TEXT[before]}"


def md(text):
    return str(text).replace("|", "\\|").replace("\n", " ")


def clock(frame):
    s = round(frame / 60)
    return f"{s // 60}:{s % 60:02d}"


def percent(v):
    return "–" if v is None else f"{v:.0%}"


def publish_media(result, run_root, wiki, slug, media_dir=None, media_url=None):
    """Copy the run's screenshots into the wiki at half size, a thumbnail, and each demo loop's video
    with a still from its middle. Returns {"shots": [(caption, path)], "thumb": path, "demos": [...]}."""
    media = {"shots": [], "thumb": None, "demos": []}
    dest = wiki / "images" / slug / result["id"]
    if dest.exists():
        shutil.rmtree(dest)
    dest.mkdir(parents=True)
    thumb_src = None
    for c in result.get("checks", []):
        m = c.get("milestone") or {}
        src = Path(m["file"]) if m.get("reached") and m.get("file") else Path(c["file"])
        frame = m["frame"] if m.get("reached") else c["frame"]
        if not src.is_absolute():
            src = run_root / src
        if not src.exists():
            continue
        w, h, rgb = read_png(src)
        sw, sh, small = downscale(w, h, rgb, 2)
        out = dest / f"{c['name']}.png"
        write_png(out, sw, sh, small)
        media["shots"].append((f"{c['name']}, {clock(frame)}", out.relative_to(wiki)))
        if thumb_src is None or c.get("lit", 0) >= BOOT_LIT:
            thumb_src = (w, h, rgb)
    if thumb_src:
        tw, th, tiny = downscale(*thumb_src, 3)
        write_png(dest / "thumb.png", tw, th, tiny)
        media["thumb"] = (dest / "thumb.png").relative_to(wiki)
    for d in result.get("demos", []):
        clip = Path(d["clip"]) if d.get("clip") else None
        if not clip or not clip.exists():
            continue
        name = demo_file(d)
        length = d["end"] - d["start"] + 1
        subprocess.run(["ffmpeg", "-y", "-hide_banner", "-loglevel", "error", "-ss", f"{length / 120:.3f}",
                        "-i", str(clip), "-frames:v", "1", str(dest / f"{name}.png")],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        if media_dir:  # GitHub serves a wiki's files as downloads; a Pages site plays videos in the browser
            (media_dir / slug / result["id"]).mkdir(parents=True, exist_ok=True)
            shutil.copyfile(clip, media_dir / slug / result["id"] / f"{name}.mp4")
            link = f"{media_url.rstrip('/')}/{slug}/{result['id']}/{name}.mp4"
        else:
            shutil.copyfile(clip, dest / f"{name}.mp4")
            link = (dest / f"{name}.mp4").relative_to(wiki)
        poster = dest / f"{name}.png"
        media["demos"].append({"name": d["name"], "clip": link, "feature": d.get("feature"),
                               "poster": poster.relative_to(wiki) if poster.exists() else None,
                               "caption": f"{d['name']}, {clock(length)} ▶"})
    if not any(dest.iterdir()):  # not tested: nothing to show
        dest.rmdir()
    return media


def demo_summary(demo):
    """What a release's results keep about a demo loop."""
    return {k: demo.get(k) for k in ("video_match", "audio_match", "audio_level", "moved", "reached")}


def demo_name(name, d):
    """A demo's name, marked when it went wrong or has a known issue."""
    return md(name) + (" ⚠️" if d.get("problems") or d.get("known_issue") else "")


def perf_summary(perf, before, changes, results):
    """A few lines on the release's performance against the one it is compared with."""
    if not before:
        return ["The first release measured on this machine; there is nothing to compare with yet.", ""]
    lines = [f"Against **{md(before['release'])}** on the same machine: overall speed "
             f"{geomean(1 + c[0] for c in changes.values()) - 1:+.1%} (geometric mean over {len(changes)} games).", ""]
    flagged = sorted((i for i, c in changes.items() if c[2]), key=lambda i: changes[i][0])
    for i in flagged:
        name = results[i]["name"] if i in results else i
        speed, mem, flags = changes[i]
        lines.append(f"- ⚠️ [{md(name)}]({page_link(name)}): {', '.join(flags)} ({speed:+.1%} speed, {mem:+.1%} memory)")
    return lines + ([""] if flagged else ["No game got slower or bigger beyond the noise.", ""])


def release_lines(spec):
    """The ways a disc or file came out, each with the images or files known of it and their hashes."""
    if not spec.get("release"):
        return []
    lines = ["## Releases and disc images", "",
             "| Release | File | Size | CRC32 | MD5 | SHA-1 |", "|---|---|---|---|---|---|"]
    for r in spec["release"]:
        about = ", ".join([md(r["name"])] + [md(str(r[k])) for k in ("publisher", "year") if r.get(k)] +
                          [f"{k} {md(str(r[k]))}" for k in ("serial", "barcode", "version") if r.get(k)])
        if r.get("notes"):
            about += f"<br><small>{md(r['notes'])}</small>"
        files = r.get("file", [])
        if not files:
            lines.append(f"| {about} | not dumped yet | | | | |")
        for n, f in enumerate(files):
            source = f.get("source", "")
            if source and f.get("url"):
                source = f"[{md(source)}]({f['url']})"
            name = f"`{f['name']}`" + (f"<br><small>{source}</small>" if source else "")
            lines.append(f"| {about if n == 0 else ''} | {name} | {f['size']:,} | `{f['crc32']}` | `{f['md5']}` | "
                         f"`{f['sha1']}` |")
    return lines + [""]


def demo_line(d):
    """A demo's comparison with its reference, for the tables."""
    if d.get("video_match") is None:
        return "–", "–", "not recorded"
    moved = d.get("moved", 0)
    timing = "as the reference" if not moved else f"{abs(moved)} frames {'later' if moved > 0 else 'earlier'}"
    sound = "–" if d.get("audio_match") is None else f"{d['audio_match']:.2f}"
    return percent(d["video_match"]), sound, timing


def cmd_report(args):
    run_root = Path(args.run).resolve()
    wiki = Path(args.wiki).resolve()
    results = {r["id"]: r for r in json.loads((run_root / "results.json").read_text())}
    specs = {s["id"]: s for s in load_specs(None)}
    for i, s in specs.items():  # listed since the run: not tested
        if i not in results:
            results[i] = {"id": i, "name": s.get("name", i), "status": "missing", "checks": []}
        results[i]["name"] = s.get("name", i)
    for i, r in results.items():  # with the specs as they are now: a known issue added since counts
        if r.get("demos") and i in specs:
            for d, sd in zip(r["demos"], spec_demos(specs[i])):
                if sd.get("known_issue"):
                    d["known_issue"], d["reached"] = sd["known_issue"], False
            screens = r.get("reached_screens") or ("title" if r["reached"] in ("game-loop", "demo-buggy") else r["reached"])
            r["reached"] = with_demos(screens, r["demos"], specs[i])
    slug = release_slug(args.release)
    date = args.date or time.strftime("%Y-%m-%d")
    bench_file = Path(args.bench) if args.bench else run_root / "bench.json"
    bench = json.loads(bench_file.read_text()) if bench_file.exists() else None
    perf = bench and {"host": bench["host"], "frames": bench["frames"], "repeat": bench["repeat"],
                      "games": {i: {k: g[k] for k in ("speed", "spread", "max_rss_kb")}
                                for i, g in bench["games"].items() if g.get("result") == "done"}}

    (wiki / "releases").mkdir(parents=True, exist_ok=True)
    (wiki / "releases" / f"{slug}.json").write_text(json.dumps({
        "release": args.release, "slug": slug, "commit": args.commit, "date": date,
        "games": {i: {"name": r["name"], "reached": r.get("reached", r["status"]),
                      "demos": {d["name"]: demo_summary(d) for d in r.get("demos", [])}}
                  for i, r in results.items()}, **({"perf": perf} if perf else {})}, indent=1) + "\n")
    history = sorted((json.loads(f.read_text()) for f in (wiki / "releases").glob("*.json")),
                     key=lambda h: (h["date"], h["release"]))
    mine = next(i for i, h in enumerate(history) if h["slug"] == slug)
    previous = history[mine - 1] if mine > 0 else None
    # the last earlier release measured on the same machine, as figures from another don't compare
    perf_before = next((h for h in reversed(history[:mine]) if perf and h.get("perf", {}).get("host") == perf["host"]),
                       None)
    perf_changes = bench_changes(perf, perf_before["perf"]) if perf_before else {}

    print(f"{len(results)} games, release {args.release}, previous {previous['release'] if previous else 'none'}")
    with concurrent.futures.ThreadPoolExecutor(args.jobs) as ex:
        media_dir = Path(args.media).resolve() if args.media else None
        media = dict(zip(results, ex.map(lambda r: publish_media(r, run_root, wiki, slug, media_dir, args.media_url),
                                         results.values())))

    built = f"`{args.commit}`" if args.commit else "an unrecorded commit"
    if args.repo_url and args.commit:
        built = f"[`{args.commit[:7]}`]({args.repo_url}/commit/{args.commit})"
    spec_link = (lambda i: f"[tests/games/{i}.toml]({args.spec_url.rstrip('/')}/{i}.toml)") if args.spec_url \
        else (lambda i: f"`tests/games/{i}.toml`")
    release_page = f"Release-{slug}"
    written = []

    def write_page(name, lines):
        (wiki / f"{name}.md").write_text("\n".join(lines))
        written.append(f"{name}.md")

    def reached(i):
        return results[i].get("reached", results[i]["status"])

    def warn(i):
        exp = expected_reach(specs.get(i, {}))
        r = reached(i)
        return exp and r in STATUSES and STATUSES.index(r) < STATUSES.index(exp)

    def row(i):
        thumb = media[i]["thumb"]
        before = previous["games"].get(i, {}).get("reached") if previous else None
        img = f'<img src="{thumb}" width="240">' if thumb else ""
        cells = [img, f"[{md(results[i]['name'])}]({page_link(results[i]['name'])})", official_text(specs.get(i, {})),
                 status_text(reached(i), specs.get(i)) + (" ⚠️" if warn(i) else "")]
        if previous:
            cells.append(change_text(reached(i), before))
        return "| " + " | ".join(cells) + " |"

    head = "|  | {} | Status | Tested |" + (f" Since {md(previous['release'])} |" if previous else "")
    rule = "|---|---|---|---|" + ("---|" if previous else "")
    groups = {title: [] for title in KINDS.values()}
    for i in sorted(results, key=lambda i: results[i]["name"].lower()):
        groups[KINDS[specs.get(i, {}).get("kind", "homebrew")]].append(i)
    counts = {}
    for i in results:
        counts[reached(i)] = counts.get(reached(i), 0) + 1

    note = [args.note, ""] if args.note else []
    lines = [f"How each game does in **{md(args.release)}**, built from {built} and tested on {date}.", ""] + note + [
             "- **Status** is the maintainer's verdict after playing the game.",
             "- **Tested** is how far the automated run got on its own, without anyone playing: it boots, "
             "shows its title screen, or plays its demo loops (**Game loop**; **Demo loop buggy** when one of "
             "them goes wrong). ⚠️ marks a game that got less "
             "far than its status says it should.",
             "- A game's page has its screenshots, its demo loops as videos with sound, its history and reports.",
             "- A NUON-enhanced movie plays with a DVD player's firmware (Samsung DVD-N501). **Tested** says "
             "whether it got to its DVD **Menu** or **Plays the film**; its page has its NUON features, worked "
             "by a script of remote control presses and recorded like demo loops.",
             "", "Tested: " + ", ".join(f"{STATUS_TEXT.get(k, 'Not tested')} {v}" for k, v in
                                       sorted(counts.items(), key=lambda kv: -STATUSES.index(kv[0])
                                              if kv[0] in STATUSES else 1)), ""]
    for title, ids in groups.items():
        if ids:
            what = {KINDS["sampler"]: "Disc", KINDS["movie"]: "Movie"}.get(title, "Game")
            lines += [f"## {title}", "", head.format(what), rule] + [row(i) for i in ids] + [""]
    tracker = f"[a bug report]({args.issues_url})" if args.issues_url else "a bug report"
    lines += ["## Reporting a problem", "",
              f"Found a game that doesn't work as it says here? Please file {tracker} describing the problem: "
              "the game, the Nuance version or build and the platform you ran it on, what you did and what "
              "happened. A screenshot or video helps.", ""]
    write_page("Compatibility", lines)

    # what changed since the previous release, and how each demo loop compares with its reference
    rel = [f"Built from {built}, tested on {date}. [All games](Compatibility)", ""] + note
    if not previous:
        rel += ["The first release tested; there is nothing to compare with yet.", ""]
    else:
        changed = [i for i in results if previous["games"].get(i, {}).get("reached") != reached(i)]
        rel += [f"Compared with **{md(previous['release'])}** ({previous['date']}).", ""]
        if not changed:
            rel += ["No game got further or less far.", ""]
        else:
            rel += ["| Game | Before | Now |", "|---|---|---|"]
            for i in sorted(changed, key=lambda i: results[i]["name"].lower()):
                before = previous["games"].get(i, {}).get("reached")
                rel.append(f"| [{md(results[i]['name'])}]({page_link(results[i]['name'])}) | "
                           f"{status_text(before, specs.get(i)) if before else 'not tested'} | {status_text(reached(i), specs.get(i))} |")
            rel.append("")
    demo_games = [i for i in sorted(results, key=lambda i: results[i]["name"].lower()) if results[i].get("demos")]
    if demo_games:
        features = any(d.get("feature") for i in demo_games for d in results[i]["demos"])
        rel += ["## Demo loops" + (" and NUON features" if features else ""), "",
                "Each demo loop" + (" and each NUON feature of a movie" if features else "") +
                " is recorded and compared with the reference recording: how many of its frames "
                "look alike, and how closely the loudness of its sound follows the reference's (1 = the same).", "",
                "| Game | Demo | Picture alike | Sound | Timing |", "|---|---|---|---|---|"]
        for i in demo_games:
            for d in results[i]["demos"]:
                pic, sound, timing = demo_line(d)
                rel.append(f"| [{md(results[i]['name'])}]({page_link(results[i]['name'])}) | {demo_name(d['name'], d)} | "
                           f"{pic} | {sound} | {timing} |")
        rel.append("")
    if perf:
        rel += ["## Performance", ""] + perf_summary(perf, perf_before, perf_changes, results) + [
                "[All figures](Performance)", ""]
    write_page(release_page, rel)

    if perf:
        def mb(kb):
            return f"{kb / 1024:.0f} MB"
        lines = [f"How fast each game runs in **{md(args.release)}** and how much memory it takes, measured on "
                 f"{md(perf['host'])}.", "",
                 f"- **Speed** is emulated time per second of CPU time over the first {perf['frames']} frames "
                 f"({clock(perf['frames'])}), the median of {perf['repeat']} runs: 1× is as fast as a NUON, higher "
                 "is faster. ± is how far the runs typically were from that, which is about how much of a change "
                 "is noise.",
                 "- **Memory** is the most the emulator process took, without the graphics driver.",
                 f"- ⚠️ marks a game more than {BENCH_SLOWER:.0%} slower (and more than the noise), or taking more than "
                 f"{BENCH_MEMORY:.0%} more memory, than in the release compared with.", ""]
        lines += perf_summary(perf, perf_before, perf_changes, results)
        since = f" | Since {md(perf_before['release'])} | |" if perf_before else " |"
        lines += ["| Game | Speed | Memory" + since, "|---|---|---|" + ("---|---|" if perf_before else "")]
        for i in sorted(perf["games"], key=lambda i: results.get(i, {}).get("name", i).lower()):
            g = perf["games"][i]
            name = results[i]["name"] if i in results else i
            row = f"| [{md(name)}]({page_link(name)}) | {g['speed']:.2f}× ±{g['spread']:.0%} | {mb(g['max_rss_kb'])} |"
            if perf_before:
                c = perf_changes.get(i)
                row += (f" {c[0]:+.1%} speed, {c[1]:+.1%} memory | {'⚠️ ' + ', '.join(c[2]) if c[2] else ''} |"
                        if c else " new | |")
            lines.append(row)
        lines.append("")
        write_page("Performance", lines)

    # a page per game
    for i, r in results.items():
        spec, m = specs.get(i, {}), media[i]
        about = " · ".join(str(x) for x in (spec.get("developer"), spec.get("year")) if x)
        o = spec.get("official")
        lines = []
        if spec.get("description"):
            lines += [spec["description"] + (f" ({about})" if about else ""), ""]
        lines += ["| Status | Tested in " + md(args.release) + " |", "|---|---|",
                  f"| {official_text(spec)}" + (f" (as of {md(o.get('version', '?'))})" if o else "") +
                  f" | {status_text(reached(i), spec)}" + (" ⚠️" if warn(i) else "") + " |", ""]
        if o and o.get("notes"):
            lines += [o["notes"], ""]
        if r.get("error") and r["status"] != "missing":
            lines += [f"The test run ended early: {md(r['error'])}.", ""]
        cols = [(c, f'<img src="{p}" width="360">') for c, p in m["shots"]]
        if m["demos"]:
            d = m["demos"][0]
            still = f'<img src="{d["poster"]}" width="360">' if d["poster"] else "▶"
            more = f" (1 of {len(m['demos'])})" if len(m["demos"]) > 1 else ""
            what = "NUON feature" if d.get("feature") else "demo loop"
            cols.append((f"{what}{more} ▶", f'<a href="{d["clip"]}">{still}</a>'))
        if cols:
            lines += [f"## Screenshots ({md(args.release)})", "",
                      "| " + " | ".join(c for c, _ in cols) + " |", "|" + "---|" * len(cols),
                      "| " + " | ".join(x for _, x in cols) + " |", ""]
        got = {d["name"]: d for d in r.get("demos", [])}
        stills = {d["name"]: d for d in m["demos"]}
        sections = [("Demo loops", "Demo", "What the game plays by itself between showings of its title screen",
                     [sd for sd in spec_demos(spec) if not sd.get("feature")]),
                    ("NUON features", "Feature", "What the disc's NUON program shows when the test's script works "
                     "it with the remote", [sd for sd in spec_demos(spec) if sd.get("feature")])]
        for title, what, about, entries in sections:
            if not entries:
                continue
            described = any(sd.get("description") for sd in entries)
            lines += [f"## {title}", "",
                      f"{about}, recorded with sound "
                      "(click a still for the video) and compared with the reference recording: how many frames "
                      "look alike, and how closely the loudness of the sound follows the reference's (1 = the same).", "",
                      f"| Video | {what} |" + (" What it shows |" if described else "") +
                      " Frames (reference) | Length | Picture alike | Sound | Timing |",
                      "|---|---|" + ("---|" if described else "") + "---|---|---|---|---|"]
            for sd in entries:
                pic, sound, timing = demo_line(got.get(sd["name"], {}))
                v = stills.get(sd["name"])
                video = (f'<a href="{v["clip"]}"><img src="{v["poster"]}" width="240"></a>' if v and v["poster"]
                         else f'[▶]({v["clip"]})' if v else "")
                lines.append(f"| {video} | {demo_name(sd['name'], got.get(sd['name'], {}))} |" +
                             (f" {md(sd.get('description', ''))} |" if described else "") +
                             f" {sd['start']}–{sd['end']} | {clock(sd['end'] - sd['start'] + 1)} | {pic} | {sound} | {timing} |")
            lines.append("")
        if spec_demos(spec):
            problems = [f"{d['name']}: known issue: {d['known_issue']}" for d in r.get("demos", [])
                        if d.get("known_issue")] + \
                       [p for d in r.get("demos", []) for p in d["problems"]] + \
                       ([r["demo_error"]] if r.get("demo_error") else [])
            lines += [f"- {md(p)}" for p in problems] + ([""] if problems else [])
        lines += release_lines(spec)
        alike_head = "Features alike" if spec.get("kind") == "movie" else "Demo loops alike"
        lines += ["## History", "", f"| Release | Tested on | Tested | {alike_head} | Speed |", "|---|---|---|---|---|"]
        for h in reversed(history):
            g = h["games"].get(i)
            if g:
                ds = list((g.get("demos") or {}).values())
                alike = f"{sum(1 for d in ds if d.get('reached'))} of {len(ds)}" if ds else "–"
                p = h.get("perf", {}).get("games", {}).get(i)
                speed = f"{p['speed']:.2f}×" if p else "–"
                lines.append(f"| [{md(h['release'])}](Release-{h['slug']}) | {h['date']} | {status_text(g['reached'], spec)} | "
                             f"{alike} | {speed} |")
        lines.append("")
        if spec.get("report"):
            lines += ["## Reports", ""]
            for rep in sorted(spec["report"], key=lambda x: str(x.get("date", "")), reverse=True):
                where = ", ".join(str(x) for x in (rep.get("version"), rep.get("platform")) if x)
                when = f", {rep['date']}" if rep.get("date") else ""
                issue = f" (#{rep['issue']})" if rep.get("issue") else ""
                lines.append(f"- **{md(where)}**, {md(rep['by'])}{when}: {md(rep['text'])}{issue}")
            lines.append("")
        if spec.get("known_issue"):
            lines += ["## Known issue", "", spec["known_issue"], ""]
        lines += [f"Test spec: {spec_link(i)}", ""]
        write_page(page_name(r["name"]), lines)

    releases = " · ".join(f"[{md(h['release'])}](Release-{h['slug']})" for h in reversed(history))
    perf_link = "\n\n**[Performance](Performance)**" if perf or (wiki / "Performance.md").exists() else ""
    (wiki / "_Sidebar.md").write_text(f"**[Compatibility](Compatibility)**{perf_link}\n\nReleases: {releases}\n")
    if not (wiki / "Home.md").exists():
        (wiki / "Home.md").write_text("See [Compatibility](Compatibility) for how each game runs, and the release "
                                      "pages for what changed.\n")
    # pages an earlier report wrote that this one didn't: a game renamed or gone. Other release pages stay.
    generated = wiki / ".generated.json"
    before = set(json.loads(generated.read_text())) if generated.exists() else set()
    for stale in before - set(written):
        if not stale.startswith("Release-"):
            (wiki / stale).unlink(missing_ok=True)
    generated.write_text(json.dumps(sorted(before | set(written) - {s for s in before - set(written)
                                                                     if not s.startswith("Release-")}), indent=1))
    print(f"wrote {wiki}: Compatibility.md, {release_page}.md, {len(results)} game pages")
    return 0


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest="cmd", required=True)

    it = sub.add_parser("instructiontest", help="run instructiontest.cof")
    it.add_argument("--cli")
    it.add_argument("--no-jit", action="store_true", help="interpreter only")
    it.add_argument("--frames", type=int, default=600)
    it.add_argument("--out", help="keep the screenshot and logs here")
    it.set_defaults(func=cmd_instructiontest)

    run = sub.add_parser("run", help="run the game test specs")
    run.add_argument("--cli")
    run.add_argument("--games-dir", help="default: $NUANCE_GAMES_DIR")
    run.add_argument("--refs", help=f"reference images, default: $NUANCE_TEST_REFS or {DEFAULT_REFS}")
    run.add_argument("--out", help="default: test-results/<timestamp>")
    run.add_argument("--filter", help="regex on spec id and name")
    run.add_argument("--generate", action="store_true", help="save this run's screenshots as the references")
    run.add_argument("--every", type=int, default=0, help="also a screenshot every N frames (for compare)")
    run.add_argument("--jobs", type=int, default=max(1, (os.cpu_count() or 2) // 2))
    run.add_argument("--timeout", type=float, default=900, help="host seconds per game, at least 1 per 15 frames")
    run.add_argument("--no-demo", action="store_true", help="don't record and compare the demo loops")
    run.add_argument("--cli-args", default="", help="more nuance-cli options for every game, e.g. \"--no-jit\"")
    run.add_argument("--player-rom", help="a DVD player's firmware ROM for the movies, default: $NUANCE_PLAYER_ROM")
    run.set_defaults(func=cmd_run)

    cmp = sub.add_parser("compare", help="compare two runs' screenshots")
    cmp.add_argument("a", help="baseline run directory")
    cmp.add_argument("b", help="run to check")
    cmp.add_argument("--out", help="default: <b>/compare")
    cmp.set_defaults(func=cmd_compare)

    rep = sub.add_parser("report", help="write compatibility pages for a GitHub wiki from a run")
    rep.add_argument("run", help="a `run` result directory")
    rep.add_argument("--wiki", required=True, help="a clone of the wiki repository")
    rep.add_argument("--release", required=True, help="what was tested, e.g. 0.6.8")
    rep.add_argument("--commit", help="the commit it was built from")
    rep.add_argument("--date", help="default: today")
    rep.add_argument("--note", help="a line about the build, shown under the release")
    rep.add_argument("--issues-url", help="where to file bug reports, for the Reporting a problem section")
    rep.add_argument("--media", help="put the demo videos in this directory (a GitHub Pages checkout) ...")
    rep.add_argument("--media-url", help="... served from this URL")
    rep.add_argument("--repo-url", help="for commit links, e.g. https://github.com/<owner>/<repo>")
    rep.add_argument("--spec-url", help="where the specs are browsed, for links from the game pages")
    rep.add_argument("--bench", help="a `bench` result for the Performance page, default: <run>/bench.json")
    rep.add_argument("--jobs", type=int, default=max(1, (os.cpu_count() or 2) // 2))
    rep.set_defaults(func=cmd_report)

    bench = sub.add_parser("bench", help="measure each game's speed and memory, against a baseline if given")
    bench.add_argument("--cli")
    bench.add_argument("--games-dir", help="default: $NUANCE_GAMES_DIR")
    bench.add_argument("--out", help="default: test-results/bench-<timestamp>")
    bench.add_argument("--filter", help="regex on spec id and name")
    bench.add_argument("--frames", type=int, default=1200, help="frames per run (60 a second)")
    bench.add_argument("--repeat", type=int, default=3, help="runs per game; the median counts")
    bench.add_argument("--baseline", help="an earlier bench.json to compare with; exits 1 on a regression")
    bench.add_argument("--slower", type=float, default=BENCH_SLOWER, help="slowdown that counts, default 0.05")
    bench.add_argument("--memory", type=float, default=BENCH_MEMORY, help="memory growth that counts, default 0.10")
    bench.add_argument("--cli-args", default="", help="more nuance-cli options for every game")
    bench.set_defaults(func=cmd_bench)

    args = p.parse_args()
    sys.exit(args.func(args))


if __name__ == "__main__":
    main()
