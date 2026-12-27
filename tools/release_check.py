"""Chameleon's checks before a release, on this Windows machine with its installed synths.

usage: python -I -X utf8 tools/release_check.py [--build build] [--quick] [--online] [--only NAME]

1. ctest: the unit tests, the crash guard (a plugin that crashes on purpose) and Surge / Odin.
2. Every installed synth Chameleon was tried with, in CLAP and VST3 (--quick: the first found):
   it plays, its saved state plays the same, a preset of its own changes the sound.
3. Pitch: A3 is 220 Hz at 44.1 and 48 kHz (Dexed's init voice).
4. Chameleon in a host at 44.1 kHz with an MCP client: the tools answer, and the synth in the DAW
   keeps its pitch after the client rendered (that render runs on a second instance).
   --online: also searches sample.cloud and loads a Dexed preset (it goes into the signed-in
   user's library, as a click on the site does).

Before all that: a local samplecloud-cpp is the commit cmake/Dependencies.cmake pins.

Exit 0 when everything passed. Needs a Release build (cmake --build build --config Release).
"""
import argparse
import json
import math
import os
import re
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SYS = Path(os.environ.get("CommonProgramFiles", r"C:\Program Files\Common Files"))
USR = Path(os.environ.get("LOCALAPPDATA", "")) / "Programs" / "Common"

# name, format, module paths (the first that exists), a preset file of its own (or None)
SYNTHS = [
    ("Dexed", "clap", ["CLAP/Dexed.clap"], "tests/data/dexed-celesta.syx"),
    ("Dexed", "vst3", ["VST3/Dexed.vst3"], "tests/data/dexed-celesta.syx"),
    ("Surge XT", "clap", ["CLAP/Surge XT.clap"], "surge:Basses/Attacky.fxp"),
    ("Surge XT", "vst3", ["VST3/Surge XT.vst3"], "surge:Basses/Attacky.fxp"),
    ("Odin 2", "clap", ["CLAP/Odin2.clap"], None),
    ("Odin 2", "vst3", ["VST3/Odin2.vst3"], None),
    ("Vital", "clap", ["CLAP/Vital.clap"], None),
    ("Vital", "vst3", ["VST3/Vital.vst3"], None),
    ("OB-Xf", "clap", ["CLAP/Surge Synth Team/OB-Xf.clap"], None),
    ("Monique", "clap", ["CLAP/Surge Synth Team/MoniqueMonosynth.clap"], None),
    ("FB-3300", "clap", ["CLAP/fb3300_1_2_5_clap/fb330064.clap"], None),
    ("JC303", "clap", ["CLAP/JC303.clap"], None),
    ("Firefly", "clap", ["CLAP/FireflySynth2.clap"], None),
    ("Six Sines", "clap", ["CLAP/BaconPaul/Six Sines.clap"], None),
    ("TAL-NoiseMaker", "clap", ["CLAP/TAL-NoiseMaker.clap"], None),
    ("TyrellN6", "clap", ["CLAP/u-he/TyrellN6.clap"], None),
]

results = []  # (check, ok, detail)


def report(check, ok, detail=""):
    results.append((check, ok, detail))
    print(f"  {'PASS' if ok else 'FAIL'}  {check}{'  ' + detail if detail else ''}", flush=True)


def find_module(rel_paths):
    for rel in rel_paths:
        for base in (SYS, USR):
            p = base / rel
            if p.exists():
                return p
    return None


def surge_preset(rel):
    for base in (USR / "SurgeXTData", Path(os.environ.get("ProgramData", r"C:\ProgramData")) / "Surge XT"):
        p = base / "patches_factory" / rel
        if p.exists():
            return p
    return None


def read_wav(path):
    """Mono samples of a 16-bit or float32 WAV, and its rate."""
    b = Path(path).read_bytes()
    pos, fmt, data = 12, None, None
    while pos + 8 <= len(b):
        cid, size = b[pos:pos + 4], struct.unpack_from("<I", b, pos + 4)[0]
        if cid == b"fmt ":
            fmt = struct.unpack_from("<HHIIHH", b, pos + 8)
        elif cid == b"data":
            data = b[pos + 8:pos + 8 + size]
        pos += 8 + size + (size & 1)
    tag, channels, rate, _, _, bits = fmt
    if bits == 32:
        vals = struct.unpack(f"<{len(data) // 4}f", data[:len(data) // 4 * 4])
    else:
        vals = [v / 32768.0 for v in struct.unpack(f"<{len(data) // 2}h", data[:len(data) // 2 * 2])]
    mono = [sum(vals[i:i + channels]) / channels for i in range(0, len(vals) - channels + 1, channels)]
    return mono, rate


def rms_db(x):
    if not x:
        return -200.0
    return 10 * math.log10(max(sum(v * v for v in x) / len(x), 1e-20))


def brightness(x):
    """Zero crossings per sample: a cheap measure of how bright a sound is."""
    return sum(1 for a, b in zip(x, x[1:]) if (a < 0) != (b < 0)) / max(len(x), 1)


def pitch_hz(x, rate, lo=100.0, hi=400.0):
    """Autocorrelation pitch of a steady tone, None when there is no sound."""
    n = min(len(x), 4096)
    x = x[:n]
    if rms_db(x) < -60:
        return None
    lags = range(int(rate / hi), int(rate / lo) + 2)
    ac = {lag: sum(x[i] * x[i + lag] for i in range(n - lag)) / (n - lag) for lag in lags}
    best = max(ac.values())
    lag = next(lg for lg in lags if ac[lg] >= 0.9 * best and ac[lg] >= ac.get(lg - 1, -1e9) and ac[lg] >= ac.get(lg + 1, -1e9))
    a, b, c = ac.get(lag - 1, ac[lag]), ac[lag], ac.get(lag + 1, ac[lag])
    shift = 0.5 * (a - c) / (a - 2 * b + c) if (a - 2 * b + c) != 0 else 0.0
    return rate / (lag + shift)


def cents(f, ref):
    return 1200 * math.log2(f / ref)


def run(cmd, timeout=120, env=None):
    e = dict(os.environ)
    e.update(env or {})
    p = subprocess.run([str(c) for c in cmd], capture_output=True, text=True, encoding="utf-8", errors="replace",
                       timeout=timeout, env=e)
    return p.returncode, p.stdout + p.stderr


def render(build, fmt, module, out, *extra):
    code, text = run([build / "Release" / "scc-render.exe", fmt, module, "--notes", "C4:0.2:1.2", "--seconds", "2",
                      "--out", out, *extra])
    return code, text


def check_library(build):
    """A local checkout of samplecloud-cpp must be what the release build fetches: else it is tested with other code."""
    cache = (build / "CMakeCache.txt").read_text(encoding="utf-8", errors="replace")
    local = re.search(r"^FETCHCONTENT_SOURCE_DIR_SAMPLECLOUD:\w+=(.+)$", cache, re.M)
    if not local:
        return  # fetched, so it is the pinned one
    deps = (ROOT / "cmake" / "Dependencies.cmake").read_text(encoding="utf-8")
    pinned = re.search(r"samplecloud-cpp\.git\s+GIT_TAG (\w+)", deps).group(1)
    head = run(["git", "-C", local.group(1), "rev-parse", "HEAD"])[1].strip()
    changed = run(["git", "-C", local.group(1), "status", "--porcelain", "-uno"])[1].strip()
    report("samplecloud-cpp is the pinned one", head == pinned and not changed,
           "" if head == pinned and not changed else f"here {head[:7]}{' with changes' if changed else ''}, a release gets {pinned[:7]}")


def check_ctest(build, args):
    print("ctest", flush=True)
    cmake_bin = Path(r"C:\Program Files\Microsoft Visual Studio\2022\Professional\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin")
    ctest = cmake_bin / "ctest.exe" if (cmake_bin / "ctest.exe").exists() else "ctest"
    code, text = run([ctest, "-C", "Release", "--test-dir", build], timeout=600)
    summary = next((l for l in text.splitlines() if "tests passed" in l), text.strip().splitlines()[-1:] or "")
    report("ctest", code == 0, summary if isinstance(summary, str) else "")
    if code != 0:
        print(text[-3000:])


def check_synths(build, args, tmp):
    print("synths", flush=True)
    seen = set()
    for name, fmt, rels, preset in SYNTHS:
        if args.only and args.only.lower() not in name.lower():
            continue
        if args.quick and name in seen:
            continue
        module = find_module(rels)
        if not module:
            continue
        seen.add(name)
        label = f"{name} {fmt.upper()}"
        base = tmp / f"{name}-{fmt}".replace(" ", "_")
        code, text = render(build, fmt, module, f"{base}-init.wav", "--save-state", f"{base}.state")
        if "scan failed" in text:
            print(f"  skip  {label}: {text.strip().splitlines()[-1]}")  # not loadable here, for Chameleon either
            continue
        if code != 0:
            report(f"{label}: plays", False, f"exit {code}: {text.strip().splitlines()[-1] if text.strip() else ''}")
            continue
        init, _ = read_wav(f"{base}-init.wav")
        report(f"{label}: plays", rms_db(init) > -60, f"rms {rms_db(init):.1f} dB")

        code, text = render(build, fmt, module, f"{base}-restored.wav", "--load-state", f"{base}.state")
        restored, _ = read_wav(f"{base}-restored.wav") if code == 0 else ([], 0)
        d = abs(rms_db(restored) - rms_db(init))
        report(f"{label}: saved state plays the same", code == 0 and d < 2.0, f"rms differs by {d:.1f} dB")

        if preset:
            path = surge_preset(preset[6:]) if preset.startswith("surge:") else ROOT / preset
            if not path:
                continue
            code, text = render(build, fmt, module, f"{base}-preset.wav", "--preset", path)
            snd, _ = read_wav(f"{base}-preset.wav") if code == 0 else ([], 0)
            changed = abs(rms_db(snd) - rms_db(init)) > 0.5 or abs(brightness(snd) - brightness(init)) > 0.05 * brightness(init)
            report(f"{label}: preset {Path(path).name} changes the sound", code == 0 and rms_db(snd) > -60 and changed,
                   f"rms {rms_db(snd):.1f} vs {rms_db(init):.1f} dB" if code == 0 else f"exit {code}")


def check_pitch(build, args, tmp):
    module = find_module(["CLAP/Dexed.clap"])
    if not module:
        return
    print("pitch", flush=True)
    for rate in (44100, 48000):
        out = tmp / f"pitch-{rate}.wav"
        code, _ = run([build / "Release" / "scc-render.exe", "clap", module, "--notes", "A3:0:1.5", "--seconds", "2",
                       "--rate", rate, "--out", out])
        x, r = read_wav(out) if code == 0 else ([], rate)
        f = pitch_hz(x[int(0.3 * r):], r) if x else None
        ok = f is not None and abs(cents(f, 220.0)) < 10
        report(f"Dexed A3 at {rate} Hz", ok, f"{f:.2f} Hz ({cents(f, 220.0):+.0f} cents)" if f else "no sound")


def check_mcp(build, args, tmp):
    synth = None
    for name, fid, rel in (("FB-3300", "de.fullbucket.FB3300", "CLAP/fb3300_1_2_5_clap/fb330064.clap"),
                           ("Dexed", "com.digital-suburban.dexed", "CLAP/Dexed.clap")):
        m = find_module([rel])
        if m:
            synth = (name, fid, m)
            break
    if not synth:
        return
    print(f"Chameleon in a host, MCP ({synth[0]})", flush=True)
    port, token = "8797", "release-check-token-0123456789"
    served = tmp / "served.wav"
    calls = [["get_status", {}], ["render", {"notes": ["C4"]}]]
    if args.online and synth[0] == "Dexed":
        calls += [["search_cloud_presets", {"limit": 2}], ["load_cloud_preset", {"id": "${2.presets.0.id}"}]]
    (tmp / "calls.json").write_text(json.dumps(calls), encoding="utf-8")
    env = dict(os.environ, SCC_MCP_PORT=port, SCC_MCP_TOKEN=token)
    host = subprocess.Popen([str(build / "Release" / "scc-test-host.exe"),
                             str(build / "plugins" / "CLAP" / "Release" / "SampleCloud Chameleon.clap"),
                             "--plugin", "clap", synth[1], str(synth[2]), "--rate", "44100", "--serve", "14",
                             "--serve-wav", str(served)], env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            text=True, encoding="utf-8", errors="replace")
    time.sleep(5)
    code, text = run([sys.executable, "-I", "-X", "utf8", ROOT / "tools" / "mcp_client.py", port, token, tmp,
                      tmp / "calls.json"], timeout=120, env={"MCP_PRINT_LIMIT": "160"})
    host_out, _ = host.communicate(timeout=60)
    for tool, _ in calls:
        line = next((l for l in text.splitlines() if l.startswith(f"== {tool} ")), "")
        report(f"MCP {tool}", "error=False" in line, line[3:90] if line else "no answer")
    report("host lived on", host.returncode == 0, f"exit {host.returncode}")
    if not served.exists():
        report("pitch in the DAW after a render", False, "no recording")
        return
    x, r = read_wav(served)
    # the held A3 restarts every 2 s: measure just after the restarts, before and after the render
    before = pitch_hz(x[int(2.3 * r):int(2.3 * r) + 4096], r)
    after = pitch_hz(x[int(12.3 * r):int(12.3 * r) + 4096], r)
    # an A (its init patch may sit an octave off) that stays where it was
    off = cents(before, 220.0) if before else 0.0
    off -= 1200 * round(off / 1200)
    ok = before and after and abs(cents(after, before)) < 10 and abs(off) < 25
    report("pitch in the DAW after a render", bool(ok),
           f"{before:.1f} Hz before, {after:.1f} Hz after" if before and after else "no sound")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", default=str(ROOT / "build"))
    ap.add_argument("--quick", action="store_true", help="one format per synth")
    ap.add_argument("--online", action="store_true", help="also search and load a preset from sample.cloud")
    ap.add_argument("--only", help="only the synths whose name has this")
    ap.add_argument("--skip-ctest", action="store_true")
    args = ap.parse_args()
    build = Path(args.build).resolve()
    tmp = Path(tempfile.mkdtemp(prefix="chameleon-check-"))
    print(f"build {build}\nscratch {tmp}")
    started = time.time()
    check_library(build)
    if not args.skip_ctest:
        check_ctest(build, args)
    check_synths(build, args, tmp)
    if not args.only:
        check_pitch(build, args, tmp)
        check_mcp(build, args, tmp)
    failed = [r for r in results if not r[1]]
    print(f"\n{len(results) - len(failed)} of {len(results)} checks passed in {time.time() - started:.0f} s")
    for check, _, detail in failed:
        print(f"  FAILED  {check}  {detail}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
