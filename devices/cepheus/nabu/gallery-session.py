#!/usr/bin/env python3
"""Mi 9 only. Keep both var_store backups on the host. Save Media at orderly stop."""
from pathlib import Path
import argparse
import os
import runpy
import subprocess as sp
import sys
import time

HERE = Path(__file__).resolve().parent
cam = runpy.run_path(str(HERE/'gallery-camera.py'))
arc = cam['archive']
BASE, KIT, SERIAL, require = (cam[k] for k in ('BASE','KIT','SERIAL','require'))
TOOLS = BASE/'a640-gallery-tools-20261228'
HOME = Path.home()/'Library/Application Support/HakiOS/Mi9-Camera'
RX = 'xnuloader'


def devices():
    return sp.check_output(['fastboot','devices'],timeout=5,text=True).split()


def stock(log):
    sp.run([sys.executable,HERE.parent/'a640/to-stock-fastboot.py',log],check=True)


def readback(folder, previous=None):
    cam['verify_kit']()
    require(devices()==[SERIAL,'fastboot'],'Нужен один Mi 9 в Fastboot')
    reply=sp.check_output(['fastboot','-s',SERIAL,'getvar','product'],text=True,stderr=sp.STDOUT,timeout=6)
    require('product: cepheus' in reply.splitlines(),'Ожидался Mi 9')
    sp.run(['fastboot','-s',SERIAL,'boot',KIT/cam['IMAGE']],check=True,timeout=25)
    for _ in range(40):
        if devices()==[RX,'fastboot']:
            break
        time.sleep(1)
    return arc['snapshot'](folder,KIT,previous)


def confirm(before, after):
    i=max(range(2),key=lambda j:before[j].get('generation',0))
    require(before[i]==after[i], 'Изменился исходный архив')
    if before==after:
        raise RuntimeError('Архив не изменился. Новых файлов нет или сохранение не удалось.')
    require(after[1-i].get('generation')==before[i]['generation']+1,'Неожиданное поколение архива')
    return after[1-i]['generation']


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--show',action='store_true')
    a=parser.parse_args()
    os.umask(0o077)
    cam['verify_kit']()
    require(cam['digest'](TOOLS/'camera-store')==cam['SAVER'],'Непроверенный camera-store')
    require(cam['digest'](TOOLS/'kernel.macho')==cam['ARCHIVE_KERNEL'],'Непроверенное ядро')
    require(all((TOOLS/tool).is_file() for tool in ('adb','zig','elftools/__init__.py')),'Нет инструментов')
    if a.show:
        print('Mi 9, 3 камеры, Venus, микрофон. Сохранение DCIM и PhotoData по Enter в окне запуска.')
        return
    folder=HOME/time.strftime('%Y%m%d-%H%M%S')
    folder.mkdir(mode=0o700,parents=True,exist_ok=False)
    print('Снимаю проверенную копию обоих слотов в',folder,flush=True)
    before=readback(folder/'before')
    stock(folder/'return.log')
    run=folder/'session'
    sp.run([sys.executable,HERE/'gallery-camera.py','manual',run,'--backup',folder/'before',
            '--saver',TOOLS/'camera-store','--zig',TOOLS/'zig','--boot'],check=True)
    # A missing observer must never be reported as a successful session.
    for i in range(8):
        time.sleep(45 if not i else 12)
        d=run/f'check-{i}'
        sp.run([sys.executable,HERE.parent/'capture-live.py',d,'--log-only'],capture_output=True)
        if (d/'kernel.log').exists() and b'camera-store: waiting for stop' in (d/'kernel.log').read_bytes():
            break
    else:
        raise RuntimeError('Регистрация сохранения не подтверждена. Сеанс оставлен запущенным.')
    print('Можно снимать. Чтобы сохранить, остановите видео и вернитесь на домашний экран.',flush=True)
    input('После этого нажмите Enter здесь. Не отключайте кабель до проверки. ')
    time.sleep(18)
    require(devices()==[RX,'fastboot'] and 'board: cepheus' in arc['rx']('getvar','board')
            and 'result: running' in arc['rx']('getvar','result'),'Сеанс уже завершился')
    print('Сохраняю медиатеку. Не перезапускайте телефон.',flush=True)
    arc['rx']('oem','stop')
    for _ in range(320):
        if devices()!=[RX,'fastboot']:
            break
        time.sleep(1)
    else:
        raise RuntimeError('Нет подтверждения остановки. Не сбрасывайте телефон во время записи.')
    # Never reset a running loader to get past a slow save.
    time.sleep(3)
    stock(folder/'saved-return.log')
    after=readback(folder/'after',folder/'before')
    stock(folder/'done.log')
    generation=confirm(before,after)
    compare=runpy.run_path(str(HERE/'gallery-compare.py'))['compare']
    compare(folder/'before',folder/'after')
    print('На UFS прочитан и проверен архив поколения',generation)


if __name__=='__main__':
    main()
