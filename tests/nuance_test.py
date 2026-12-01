#!/usr/bin/env python3
"""Test tooling around nuance-cli (see tests/README.md). Standard library only.

  instructiontest  run instructiontest.cof and read pass/fail off its screen
  run              run the game test specs in tests/games/*.toml against a build
  compare          compare two `run` results frame by frame, with an HTML report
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
        if not pattern or re.search(pattern, f.stem + " " + spec.get("name", ""), re.I):
            specs.append(spec)
    return specs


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
    frames = max([spec.get("frames", 0)] + [s["frame"] for s in shots])
    script = out / "script.txt"
    script.write_text(spec.get("script", "") + "\n" + "".join(f"{s['frame']} shot {s['name']}\n" for s in shots))
    extra = ["--shot-every", str(every)] if every else []
    extra += spec.get("options", [])
    report = run_cli(cli, game, out, frames, script, extra, timeout)
    res["report"] = {k: report.get(k) for k in ("result", "frames", "video_fields", "audio_frames", "exit_code", "wall")}
    if report.get("result") not in ("done", None) or report["exit_code"] not in (0,):
        res["status"] = "fail"
        res["error"] = f"run ended with {report.get('result')} (exit code {report['exit_code']})"
    for s in shots:
        check = {"name": s["name"], "frame": s["frame"], "file": str(out / (s["name"] + ".png")), "problems": []}
        f = Path(check["file"])
        if not f.exists():
            check["problems"].append("no screenshot")
        else:
            w, h, rgb = read_png(f)
            if s.get("not_black", True):
                lit = lit_fraction(rgb)
                check["lit"] = round(lit, 4)
                if lit < s.get("min_lit", 0.01):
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
        if check["problems"]:
            res["status"] = "fail"
        res["checks"].append(check)
    if res["known_issue"]:
        res["status"] = {"fail": "known_issue", "pass": "unexpected_pass"}.get(res["status"], res["status"])
    return res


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
        rows.append(f'<tr><td><b>{html.escape(r["name"])}</b><br><span style="color:{STATUS_COLOR.get(r["status"])}">'
                    f'{r["status"]}</span><br><small>{note}</small><br><small>{wall}s</small></td>{cells}</tr>')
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
            print(f"  {r['status']:16s} {r['name']}  {problems}", flush=True)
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

    args = p.parse_args()
    sys.exit(args.func(args))


if __name__ == "__main__":
    main()
