#!/usr/bin/env python3
"""Verify the one speaker-to-microphone sweep in a MOV extracted from UFS. No playback."""
import argparse
import hashlib
import json
from pathlib import Path
import runpy
import subprocess
import tempfile
import wave
import numpy as np


def check(movie, marker, gallery):
    a=runpy.run_path(str(Path(__file__).with_name('camera-acoustic.py')))
    event=json.loads(marker.read_text())
    proof=json.loads(gallery.read_text())
    digest=hashlib.sha256(movie.read_bytes()).hexdigest()
    match=[r for r in proof['new_assets'] if r['kind']=='movie' and r['sha256']==digest]
    if len(match)!=1 or not match[0]['verified'] or tuple(event['hz'])!=a['SWEEPS'][0]:
        raise ValueError('Film or acoustic marker differs from evidence')
    with tempfile.TemporaryDirectory() as work:
        wav=Path(work)/'samples.wav'
        subprocess.run(['afconvert','-f','WAVE','-d','LEI16',movie,wav],check=True)
        with wave.open(str(wav),'rb') as f:
            if (f.getframerate(),f.getnchannels(),f.getsampwidth())!=(a['RATE'],1,2):
                raise ValueError('Expected mono 48 kHz PCM')
            samples=np.frombuffer(f.readframes(f.getnframes()),'<i2')
            scores=a['scores'](samples)
    best,when=scores[0]
    control=max(s for s,_ in scores[1:])
    return dict(sha256=digest,playback=event,normalized_matches=scores,
                detected=0<when<len(samples)/a['RATE'] and best>max(.08,2*control))


if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__)
    for key in ('movie','marker','gallery'):
        p.add_argument(key,type=Path)
    result=check(**vars(p.parse_args()))
    print(json.dumps(result,indent=2))
    raise SystemExit(0 if result['detected'] else 1)
