#!/usr/bin/env python3
"""Independent acoustic path check. Play only on explicit request, never modify media or system volume."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile
import time
import wave

import numpy as np

RATE = 48000
SWEEPS = [(950, 1950), (2150, 1150), (1350, 2650)]


def sweep(index):
    a, b = SWEEPS[index]
    t = np.arange(round(.44 * RATE)) / RATE
    envelope = np.minimum(1, np.minimum(t, .44 - t) / .025)
    return np.sin(2 * np.pi * t * (a + (b-a)*t/.88)) * envelope


def play(folder):
    start = float((folder / 'started.txt').read_text())
    manifest = json.loads((folder / 'kit-manifest.json').read_text())
    if manifest.get("camera_mic") != 4 or manifest.get("venus_stage") != 21:
        raise ValueError("Expected live camera audio test")
    with (folder / 'acoustic-playback.jsonl').open('x') as log, tempfile.TemporaryDirectory() as work:
        for i in range(3):
            target = 263 + 154*i
            time.sleep(max(0, start+target-time.time()))
            recent = folder / 'movie-console.raw'
            if (not recent.exists() or abs(time.time()-recent.stat().st_mtime) > 20 or
                    abs(time.time()-start-target) > 5 or (folder / 'after-session.log').exists()):
                raise ValueError("Live collector missing or stale")
            output = subprocess.check_output(['system_profiler', 'SPAudioDataType'], text=True, timeout=10)
            default = next(block for block in output.split('\n\n          ') if 'Default Output Device: Yes' in block)
            if 'Output Source: Internal Speakers' not in default or 'Transport: Built-in' not in default:
                raise ValueError("Built-in speakers unavailable")
            path = Path(work) / 'probe.wav'
            with wave.open(str(path), 'wb') as f:
                f.setparams((1, 2, RATE, 0, 'NONE', ''))
                f.writeframes((sweep(i)*32760).astype('<i2').tobytes())
            sent = time.time() - start
            subprocess.run(['afplay', '-v', '0.18', str(path)], timeout=5, check=True)
            print(json.dumps(dict(clip=i+1, sent=sent, end=time.time()-start, hz=SWEEPS[i])), file=log, flush=True)


def scores(samples):
    # Normalized matched filters, including the two other sweeps as negative controls.
    w = len(sweep(0))
    n = 2**18
    filters = [np.fft.rfft(sweep(i)[::-1] / np.linalg.norm(sweep(i)), n) for i in range(3)]
    result = [(0., 0)] * 3
    for start in range(0, len(samples)-w+1, n-w+1):
        block = samples[start:start+n].astype(float)
        power = np.concatenate(([0.], np.cumsum(block**2)))
        scale = np.sqrt(np.maximum(1, power[w:]-power[:-w]))
        transform = np.fft.rfft(block, n)
        for i, template in enumerate(filters):
            corr = np.abs(np.fft.irfft(transform*template)[w-1:len(block)]) / scale
            k = int(corr.argmax())
            result[i] = max(result[i], (float(corr[k]), (k+start)/RATE))
    return result


def verify(folder):
    evidence = [json.loads(row) for row in (folder / "acoustic-playback.jsonl").read_text().splitlines()]
    if [r["clip"] for r in evidence] != [1, 2, 3]:
        raise ValueError("Missing playback event")
    for i, row in enumerate(evidence):
        movie = folder / f'clip-{i+1}' / 'camera-recording.mov'
        with tempfile.TemporaryDirectory() as work:
            wav = Path(work) / 'samples.wav'
            subprocess.run(['afconvert', '-f', 'WAVE', '-d', 'LEI16', movie, wav], check=True)
            with wave.open(str(wav), 'rb') as f:
                if (f.getframerate(), f.getnchannels(), f.getsampwidth()) != (RATE, 1, 2):
                    raise ValueError("Expected 48 kHz mono PCM")
                result = scores(np.frombuffer(f.readframes(f.getnframes()), '<i2'))
        best, when = result[i]
        control = max(score for j, (score, _) in enumerate(result) if j != i)
        row.update(sha256=hashlib.sha256(movie.read_bytes()).hexdigest(), normalized_matches=result,
                   detected=tuple(row['hz']) == SWEEPS[i] and 40 < when < 80 and best > max(.08, 2*control))
    report = folder / "acoustic-proof.json"
    report.write_text(json.dumps(evidence, indent=2)+'\n')
    print(report)
    return all(r["detected"] for r in evidence)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('folder', type=Path)
    parser.add_argument('--play-130', action='store_true', help="Play three brief test sweeps through Mac speakers")
    args = parser.parse_args()
    if args.play_130:
        play(args.folder)
    else:
        raise SystemExit(0 if verify(args.folder) else 1)
