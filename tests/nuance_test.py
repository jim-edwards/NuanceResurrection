#!/usr/bin/env python3
"""Test tooling around nuance-cli (see tests/README.md). Standard library only.

  instructiontest  run instructiontest.cof and read pass/fail off its screen
  run              run the game test specs in tests/games/*.toml against a build
  compare          compare two `run` results frame by frame, with an HTML report
  report           turn a `run` result into compatibility pages for a GitHub wiki
"""
import argparse
import concurrent.futures
import hashlib
import html
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import tomllib
import zlib
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
SPEC_DIR = REPO / "tests" / "games"
DEFAULT_REFS = SPEC_DIR / "refs"  # game screenshots are not redistributable: kept out of git

# How far a game gets, worst first. A run can show up to "in-game" by itself; "playable" and "perfect"
# take a person playing the game, so only the maintainer's [official] status uses them.
STATUSES = ["not-loading", "black-screen", "boots", "title", "in-game", "playable", "perfect"]
STATUS_TEXT = {"not-loading": "Doesn't load", "black-screen": "Black screen", "boots": "Boots", "title": "Title screen",
               "in-game": "In-game", "playable": "Playable", "perfect": "Perfect"}
STATUS_ICON = {"not-loading": "🔴", "black-screen": "🔴", "boots": "🟠", "title": "🟡", "in-game": "🟡",
               "playable": "🟢", "perfect": "🟢"}
MILESTONES = ("title", "in-game")
BOOT_LIT = 0.002  # a game boots once it draws something: "loading..." on black is about 0.5% lit
MATCH = 0.5  # default similarity() at which a milestone screenshot counts as showing its reference's screen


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
    if official and official.get("status") not in STATUSES:
        problems.append(f"official.status must be one of {', '.join(STATUSES)}")
    for r in spec.get("report", []):
        missing = [k for k in ("by", "version", "text") if k not in r]
        if missing:
            problems.append(f"a [[report]] lacks {', '.join(missing)}")
    for s in spec.get("shot", []):
        if s.get("milestone") and s["milestone"] not in MILESTONES:
            problems.append(f"shot {s.get('name')}: milestone must be one of {', '.join(MILESTONES)}")
    if problems:
        sys.exit(f"{path}: " + "; ".join(problems))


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


def run_spec(spec, cli, games_dir, refs_dir, out_root, generate, every, timeout):
    out = out_root / spec["id"]
    res = {"id": spec["id"], "name": spec.get("name", spec["id"]), "known_issue": spec.get("known_issue"),
           "checks": [], "status": "pass"}
    game = locate_game(games_dir, spec["file"])
    if not game:
        res["status"], res["error"] = "missing", f"{spec['file']} not found under {games_dir}"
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
    extra += spec.get("options", [])
    report = run_cli(cli, game, out, frames, script, extra, timeout)
    res["report"] = {k: report.get(k) for k in ("result", "frames", "video_fields", "audio_frames", "exit_code", "wall")}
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
    print(f"{len(specs)} specs, {cli}, results in {out_root}", flush=True)
    with concurrent.futures.ThreadPoolExecutor(args.jobs) as ex:
        futures = [ex.submit(run_spec, s, cli, games_dir, refs_dir, out_root, args.generate, args.every, args.timeout)
                   for s in specs]
        results = []
        for f in futures:
            r = f.result()
            results.append(r)
            problems = "; ".join(p for c in r["checks"] for p in c["problems"]) or r.get("error", "")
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


# --- compatibility pages for a GitHub wiki ---------------------------------------------------------
#
# The wiki is a git repository (<repo>.wiki.git). `report` writes into a clone of it:
#   releases/<release>.json        what each release reached, kept so later releases compare against it
#   images/<release>/<game>/*.png  the run's screenshots at half size, and a thumbnail per game
#   Compatibility.md, Release-<release>.md and a page per game, rewritten each time
# Push the clone yourself after looking at `git diff`.

def page_name(text):
    return re.sub(r"[^A-Za-z0-9]+", "-", text).strip("-")


def status_text(status):
    return f"{STATUS_ICON[status]} {STATUS_TEXT[status]}" if status in STATUS_TEXT else "⚪ Not tested"


def official_text(spec):
    o = spec.get("official")
    return status_text(o["status"]) if o else "⚪ Not rated yet"


def expected_reach(spec):
    """How far a run should get on its own when the game is as good as its official status says: the
    official status, but no further than the furthest milestone the spec has a screenshot for."""
    o = spec.get("official")
    if not o:
        return None
    furthest = max([STATUSES.index("boots")] + [STATUSES.index(s["milestone"]) for s in spec.get("shot", [])
                                                 if s.get("milestone")])
    return STATUSES[min(STATUSES.index(o["status"]), furthest)]


def change_text(now, before):
    if before is None:
        return "new"
    if now == before or now not in STATUSES or before not in STATUSES:
        return "" if now == before else f"was {STATUS_TEXT.get(before, before)}"
    arrow = "▲" if STATUSES.index(now) > STATUSES.index(before) else "▼"
    return f"{arrow} was {STATUS_TEXT[before]}"


def md(text):
    return str(text).replace("|", "\\|").replace("\n", " ")


def publish_images(result, run_root, wiki, slug):
    """Copy the run's screenshots into the wiki at half size; return [(caption, path)] and a thumbnail."""
    shots, thumb = [], None
    dest = wiki / "images" / slug / result["id"]
    dest.mkdir(parents=True, exist_ok=True)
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
        shots.append((f"{c['name']}, frame {frame} ({frame / 60:.0f} s)", out.relative_to(wiki)))
        if c.get("lit", 0) >= BOOT_LIT or thumb is None:
            tw, th, tiny = downscale(sw, sh, small, 2)
            thumb = dest / "thumb.png"
            write_png(thumb, tw, th, tiny)
    return shots, thumb.relative_to(wiki) if thumb else None


def cmd_report(args):
    run_root = Path(args.run).resolve()
    wiki = Path(args.wiki).resolve()
    results = {r["id"]: r for r in json.loads((run_root / "results.json").read_text())}
    specs = {s["id"]: s for s in load_specs(None)}
    slug = page_name(args.release)
    date = args.date or time.strftime("%Y-%m-%d")

    (wiki / "releases").mkdir(parents=True, exist_ok=True)
    (wiki / "releases" / f"{slug}.json").write_text(json.dumps({
        "release": args.release, "slug": slug, "commit": args.commit, "date": date,
        "games": {i: {"name": r["name"], "reached": r.get("reached", r["status"])} for i, r in results.items()}},
        indent=1) + "\n")
    history = sorted((json.loads(f.read_text()) for f in (wiki / "releases").glob("*.json")),
                     key=lambda h: (h["date"], h["release"]))
    mine = next(i for i, h in enumerate(history) if h["slug"] == slug)
    previous = history[mine - 1] if mine > 0 else None

    print(f"{len(results)} games, release {args.release}, previous {previous['release'] if previous else 'none'}")
    images = {}
    with concurrent.futures.ThreadPoolExecutor(args.jobs) as ex:
        for i, got in zip(results, ex.map(lambda r: publish_images(r, run_root, wiki, slug), results.values())):
            images[i] = got

    built = f"`{args.commit}`" if args.commit else "an unrecorded commit"
    if args.repo_url and args.commit:
        built = f"[`{args.commit[:7]}`]({args.repo_url}/commit/{args.commit})"
    spec_link = (lambda i: f"[tests/games/{i}.toml]({args.spec_url.rstrip('/')}/{i}.toml)") if args.spec_url \
        else (lambda i: f"`tests/games/{i}.toml`")

    def reached(i):
        return results[i].get("reached", results[i]["status"])

    def warn(i):
        exp = expected_reach(specs.get(i, {}))
        r = reached(i)
        return exp and r in STATUSES and STATUSES.index(r) < STATUSES.index(exp)

    def row(i):
        spec, (_, thumb) = specs.get(i, {}), images[i]
        before = previous["games"].get(i, {}).get("reached") if previous else None
        notes = (spec.get("official") or {}).get("notes") or spec.get("known_issue") or ""
        tested = status_text(reached(i)) + (" ⚠️" if warn(i) else "")
        img = f'<img src="{thumb}" width="120">' if thumb else ""
        cells = [img, f"[{md(results[i]['name'])}]({page_name(results[i]['name'])})", official_text(spec), tested]
        if previous:
            cells.append(change_text(reached(i), before))
        return "| " + " | ".join(cells + [md(notes)]) + " |"

    head = "|  | Game | Status | Tested |" + (f" Since {md(previous['release'])} |" if previous else "") + " Notes |"
    rule = "|---|---|---|---|" + ("---|" if previous else "") + "---|"
    groups = {"Commercial games": [], "Homebrew, demos and tools": []}
    for i in sorted(results, key=lambda i: results[i]["name"].lower()):
        groups["Commercial games" if specs.get(i, {}).get("kind") == "commercial"
               else "Homebrew, demos and tools"].append(i)
    counts = {}
    for i in results:
        counts[reached(i)] = counts.get(reached(i), 0) + 1

    lines = [f"# Compatibility", "",
             f"How each game does in **{md(args.release)}**, built from {built} and tested on {date}.", "",
             "- **Status** is the maintainer's verdict after playing the game.",
             "- **Tested** is how far the automated run got on its own. It starts each game without anyone "
             "playing, so it tells boots, title screen and in-game apart, never how well a game plays. "
             "⚠️ marks a game that got less far than its status says it should.",
             "- See a game's page for its screenshots, history and reports.", "",
             "Tested: " + ", ".join(f"{STATUS_TEXT.get(k, k)} {v}" for k, v in
                                     sorted(counts.items(), key=lambda kv: -STATUSES.index(kv[0])
                                            if kv[0] in STATUSES else 1)), ""]
    for title, ids in groups.items():
        if ids:
            lines += [f"## {title}", "", head, rule] + [row(i) for i in ids] + [""]
    lines += ["## Reporting a problem", "",
              "Open a pull request that adds a `[[report]]` to the game's spec in `tests/games/` "
              "(see `tests/README.md`), or open an issue. The status is set by the maintainer.", ""]
    (wiki / "Compatibility.md").write_text("\n".join(lines))

    # what changed since the previous release
    rel = [f"# {md(args.release)}", "", f"Built from {built}, tested on {date}. [All games](Compatibility)", ""]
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
                rel.append(f"| [{md(results[i]['name'])}]({page_name(results[i]['name'])}) | "
                           f"{status_text(before) if before else 'not tested'} | {status_text(reached(i))} |")
            rel.append("")
    (wiki / f"Release-{slug}.md").write_text("\n".join(rel))

    # a page per game
    for i, r in results.items():
        spec, (shots, _) = specs.get(i, {}), images[i]
        about = " · ".join(str(x) for x in (spec.get("developer"), spec.get("year")) if x)
        o = spec.get("official")
        lines = [f"# {md(r['name'])}", ""]
        if spec.get("description"):
            lines += [spec["description"] + (f" ({about})" if about else ""), ""]
        lines += ["| Status | Tested in " + md(args.release) + " |", "|---|---|",
                  f"| {official_text(spec)}" + (f" (as of {md(o.get('version', '?'))})" if o else "") +
                  f" | {status_text(reached(i))}" + (" ⚠️" if warn(i) else "") + " |", ""]
        if o and o.get("notes"):
            lines += [o["notes"], ""]
        if r.get("error") and r["status"] != "missing":
            lines += [f"The test run ended early: {md(r['error'])}.", ""]
        if shots:
            lines += [f"## Screenshots ({md(args.release)})", "", "| " + " | ".join(c for c, _ in shots) + " |",
                      "|" + "---|" * len(shots), "| " + " | ".join(f'<img src="{p}" width="360">' for _, p in shots)
                      + " |", ""]
        lines += ["## History", "", "| Release | Tested on | Tested |", "|---|---|---|"]
        for h in reversed(history):
            g = h["games"].get(i)
            if g:
                lines.append(f"| [{md(h['release'])}](Release-{h['slug']}) | {h['date']} | {status_text(g['reached'])} |")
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
        (wiki / f"{page_name(r['name'])}.md").write_text("\n".join(lines))

    releases = " · ".join(f"[{md(h['release'])}](Release-{h['slug']})" for h in reversed(history))
    (wiki / "_Sidebar.md").write_text(f"**[Compatibility](Compatibility)**\n\nReleases: {releases}\n")
    if not (wiki / "Home.md").exists():
        (wiki / "Home.md").write_text("# NuanceResurrection\n\nSee [Compatibility](Compatibility) for how each game "
                                      "runs, and the release pages for what changed.\n")
    print(f"wrote {wiki}: Compatibility.md, Release-{slug}.md, {len(results)} game pages")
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
    run.add_argument("--timeout", type=float, default=600, help="host seconds per game")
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
    rep.add_argument("--repo-url", help="for commit links, e.g. https://github.com/<owner>/<repo>")
    rep.add_argument("--spec-url", help="where the specs are browsed, for links from the game pages")
    rep.add_argument("--jobs", type=int, default=max(1, (os.cpu_count() or 2) // 2))
    rep.set_defaults(func=cmd_report)

    args = p.parse_args()
    sys.exit(args.func(args))


if __name__ == "__main__":
    main()
