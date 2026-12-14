"""Copy one new media file over USB; existing files are never overwritten."""
import argparse
import struct
import time
import zlib
from pathlib import Path
import serial

parser=argparse.ArgumentParser(description='通过USB将新素材传入存储卡，现有同名文件不会覆盖')
parser.add_argument('source',type=Path)
parser.add_argument('--port',default='COM9')
parser.add_argument('--name',help='存储卡上的文件名，支持中文、字母、数字、空格、下划线或横线')
args=parser.parse_args()
data=args.source.read_bytes()
name=(args.name or args.source.name).encode('utf-8')
if not 0<len(name)<=255: parser.error('文件名必须为 1 至 255 个 UTF-8 字节')
if not 0<len(data)<=64*1024*1024: parser.error('文件不能为空，且大小不能超过 64 MiB')
device=serial.Serial(port=None,baudrate=115200,timeout=.2,write_timeout=10)
device.dtr=device.rts=False
device.port=args.port
device.open()
def response(*prefixes):
    deadline=time.monotonic()+15
    while time.monotonic()<deadline:
        line=device.readline().decode('utf-8',errors='replace').strip()
        if line.startswith('FILE_ERROR'): raise RuntimeError(line)
        if line.startswith(prefixes): return line
    raise TimeoutError('开发板响应超时')

def send_chunk(chunk, offset):
    for _ in range(3):
        if device.write(chunk) != len(chunk):
            raise IOError('USB 未发送完整数据')
        reply = response('FILE_CHUNK ', 'FILE_RETRY ', 'FILE_DONE ')
        kind, position, *_ = reply.split()
        if int(position) == offset + len(chunk):
            if kind == 'FILE_DONE' and int(position) != len(data):
                raise RuntimeError('传输提前结束')
            return reply if kind == 'FILE_DONE' else None
        if kind != 'FILE_RETRY' or int(position) != offset:
            raise RuntimeError('接收长度不一致')
        print(f'USB 接收超时，正在重发偏移 {offset} 的数据块', flush=True)
    raise RuntimeError('USB 数据块重试失败')

with device:
    device.reset_input_buffer()
    checksum=zlib.crc32(data)
    device.write(b'F'+struct.pack('<BII',len(name),len(data),checksum)+name)
    response('FILE_READY')
    done = None
    for offset in range(0,len(data),4096):
        chunk=data[offset:offset+4096]
        done = send_chunk(chunk, offset)
    if done is None:
        done=response('FILE_DONE ')
    if done!=f'FILE_DONE {len(data)} {checksum:08x}': raise RuntimeError('最终校验不一致')
print('素材已传入并校验：',name.decode(),f'（{len(data)} 字节）')
