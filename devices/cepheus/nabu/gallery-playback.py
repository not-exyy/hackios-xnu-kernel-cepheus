#!/usr/bin/env python3
"""Identify displayed movie frames in 1080x2340 Photos screenshots using luma detail."""
import argparse
import json
from pathlib import Path
import subprocess
import tempfile

import numpy as np
from PIL import Image

SWIFT = """
import AVFoundation
import Foundation

let asset = AVURLAsset(url: URL(fileURLWithPath: CommandLine.arguments[1]))
let r = try AVAssetReader(asset:asset)
let o = AVAssetReaderTrackOutput(track:asset.tracks(withMediaType:.video).first!,
    outputSettings:[kCVPixelBufferPixelFormatTypeKey as String:kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange])
r.add(o)
precondition(r.startReading())
while let s = o.copyNextSampleBuffer() {
    let v = CMSampleBufferGetImageBuffer(s)!
    precondition(CVPixelBufferGetWidth(v)==1280 && CVPixelBufferGetHeight(v)==720)
    CVPixelBufferLockBaseAddress(v,.readOnly)
    let p=CVPixelBufferGetBaseAddressOfPlane(v,0)!
    let pitch=CVPixelBufferGetBytesPerRowOfPlane(v,0)
    var d = Data(capacity: 320*180)
    for y in stride(from:0,to:720,by:4) {
        for x in stride(from:0,to:1280,by:4) {
            var n=0
            for i in 0..<4 {
                let b=p.advanced(by:(y+i)*pitch+x).assumingMemoryBound(to:UInt8.self)
                n += Int(b[0])+Int(b[1])+Int(b[2])+Int(b[3])
            }
            d.append(UInt8((n+8)/16))
        }
    }
    CVPixelBufferUnlockBaseAddress(v,.readOnly)
    FileHandle.standardOutput.write(d)
}
precondition(r.status == .completed)
"""


def analyze(movie, screenshots):
    with tempfile.TemporaryDirectory() as work:
        source=Path(work)/'read.swift'
        binary=Path(work)/'read'
        source.write_text(SWIFT)
        subprocess.run(['xcrun','swiftc','-O','-suppress-warnings',source,'-o',binary],check=True)
        raw=subprocess.check_output([binary,movie])
    samples=np.rot90(np.frombuffer(raw,dtype='uint8').reshape(-1,180,320),-1,axes=(1,2))
    def detail(x):
        x=x[:,48:-48,12:-12].astype('float32')
        x=np.diff(x,axis=2).reshape(len(x),-1)
        return x/np.maximum(np.linalg.norm(x,axis=1,keepdims=True),1)
    reference=detail(samples)
    report=[]
    for path in screenshots:
        with Image.open(path) as im:
            assert im.size==(1080,2340)
            luma=np.array(im.convert('L'))[210:2130,:].reshape(320,6,180,6).mean(axis=(1,3))
        scores=reference@detail(luma[None])[0]
        j=int(np.argmax(scores))
        other=float(np.max(np.delete(scores,j)))
        report.append(dict(snapshot=path.parent.name,frame=j,similarity=float(scores[j]),
                           runner_up=other,matched=bool(scores[j]>.55 and scores[j]-other>.01)))
    return report


if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('movie',type=Path)
    p.add_argument('screenshots',type=Path,nargs='+')
    r=analyze(**vars(p.parse_args()))
    print(json.dumps(r,indent=2))
