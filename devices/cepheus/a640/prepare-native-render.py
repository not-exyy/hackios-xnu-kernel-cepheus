#!/usr/bin/env python3
"""Generate the single fixed FD640 raster stream using the host Metal encoder."""
import argparse
import os
from pathlib import Path
import platform
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
PLUGIN = HERE.parents[2] / 'components/metal/plugin'
SOURCES = 'pm4 gpu command compute texture render link compiler metallib fake_gpu'.split()


def render_stream():
    with tempfile.TemporaryDirectory(prefix='cepheus-render-') as directory:
        binary = Path(directory) / 'render-stream'
        command = [os.environ.get('CXX', 'c++'), '-std=c++17', '-pthread',
                   '-I', str(PLUGIN / 'include'), str(HERE / 'native-render-stream.cpp')]
        command.extend(str(PLUGIN / 'src' / f'{name}.cpp') for name in SOURCES)
        if platform.system() == 'Darwin':
            command.append('-Wl,-U,_hakios_bench_mark')
        subprocess.run(command + ['-o', str(binary)], check=True)
        return subprocess.check_output([str(binary)])


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    args.output.write_bytes(render_stream())
