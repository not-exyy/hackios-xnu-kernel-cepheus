#!/usr/bin/env python3
"""In a private Mi 9 gallery build route the existing physical exit gesture through save."""
from pathlib import Path
import sys
from hashlib import sha256


def apply(source):
    if sha256(source.encode()).hexdigest() != '71f525741fbe67d5e24440feb02172b51e3fc1c85ba730f1330108aa71392b00':
        raise ValueError('Expected longmic3 input.c')
    code = '''\t/* The same path as RX2 stop: request var_save before the GPU resets. */
\tuint32_t slot = 0;
\tif (PE_parse_boot_argn("gallery", &slot, sizeof(slot)) && (slot == 1 || slot == 2)) {
\t\textern void darwin_loader_request_stop(void);
\t\tdarwin_loader_request_stop();
\t\treturn;
\t}
'''
    old='\tdarwin_adreno_stop();\n\tloader_return();'
    if source.count(old)!=1:
        raise ValueError('Missing physical exit')
    return source.replace(old,code+old)


if __name__=='__main__':
    f=Path(sys.argv[1])
    if f.name!='input.c' or f.is_symlink() or f.stat().st_nlink!=1:
        raise ValueError('Use private copy of input.c')
    f.write_text(apply(f.read_text()))
