"""Exercise LVGL gestures and capture the real device scenes over USB."""
import struct
import time
import zlib
from pathlib import Path
import serial

root=Path(__file__).resolve().parents[1]
output=root/'docs/previews'
output.mkdir(parents=True,exist_ok=True)
transcript=bytearray()
device=serial.Serial(port=None,baudrate=115200,timeout=.1)
device.dtr=device.rts=False
device.port='COM9'
device.open()

def collect(seconds):
    deadline=time.monotonic()+seconds
    while time.monotonic()<deadline:
        data=device.read(max(1,device.in_waiting))
        transcript.extend(data)

def command(value,seconds=.65):
    device.write(value.encode())
    collect(seconds)

def snapshot(name):
    device.write(b'h')
    deadline=time.monotonic()+10
    while time.monotonic()<deadline:
        line=device.readline()
        if line.startswith(b'SNAPSHOT_BEGIN '):
            width,height,stride,size=map(int,line.split()[1:])
            break
        transcript.extend(line)
    else: raise TimeoutError('Snapshot header missing: '+name)
    data=bytearray()
    while len(data)<size and time.monotonic()<deadline:
        data.extend(device.read(size-len(data)))
    if len(data)!=size: raise RuntimeError('Incomplete snapshot')
    rows=bytearray()
    for y in range(height):
        rows.append(0)
        for x in range(width):
            pixel=struct.unpack_from('<H',data,y*stride+x*2)[0]
            rows.extend((((pixel>>11)&31)*255//31,((pixel>>5)&63)*255//63,(pixel&31)*255//31))
    def chunk(kind,payload):
        return struct.pack('>I',len(payload))+kind+payload+struct.pack('>I',zlib.crc32(kind+payload))
    png=b'\x89PNG\r\n\x1a\n'+chunk(b'IHDR',struct.pack('>IIBBBBB',width,height,8,2,0,0,0))
    png+=chunk(b'IDAT',zlib.compress(rows))+chunk(b'IEND',b'')
    (output/(name+'.png')).write_bytes(png)
    collect(.15)
    print('Captured',name)

try:
    command('s')
    command('j')
    command('C')
    snapshot('photo-v05')
    command('L')
    command('s')
    command('m', .9)
    command('P')
    snapshot('music-v05')
    command('M')
    snapshot('playlist-v05')
    command('N')
    command('P')
    snapshot('music-selection-v05')
    command('L')
    command('s')
    command('g', .9)
    command('C', 11)
    command('s')
    command('g', 1)
    command('u')
    command('Z')
    snapshot('video-seek-v05')
    command('u', 4)
    command('L',1)
    command('s')
    command('q')
finally:
    device.close()
    log=root/'logs/players-v05-walkthrough.txt'
    log.parent.mkdir(exist_ok=True)
    log.write_bytes(transcript)
text=transcript.decode(errors='replace')
for kind in (1,2,3):
    if f'swipe kind={kind} ' not in text: raise RuntimeError(f'Gesture missing for kind {kind}')
if 'VIDEO_RESULT source=240 decoded=240 shown=240' not in text: raise RuntimeError('The motion24.avi sample did not complete')
if 'paused=1 result=ESP_OK' not in text or 'paused=0 result=ESP_OK' not in text: raise RuntimeError('Video seek or resume failed')
if 'Guru Meditation' in text or 'assert failed' in text: raise RuntimeError('Device crash detected')
print('Media gestures, playlist and video seek walkthrough passed; log:',log)
