"""生成原创合成 JPEG 并运行生产 parser 和主机解码器。"""
import argparse
import hashlib
import io
import json
from pathlib import Path
import subprocess
from PIL import Image, ImageDraw

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--exe', required=True)
parser.add_argument('--out', type=Path, required=True)
parser.add_argument('--jpeg-source', type=Path, required=True)
args = parser.parse_args()
JPEG = args.jpeg_source.resolve()
ROOT = args.out.resolve()
ROOT.mkdir(parents=True, exist_ok=False)
ASSETS = ROOT / 'assets'
ASSETS.mkdir()

# 素材为本脚本生成的色块、运动方块和帧序号，不含外部素材。
def jpeg_bytes(image, progressive=False):
    out = io.BytesIO()
    image.save(out, format='JPEG', quality=85, subsampling=0, progressive=progressive)
    return out.getvalue()
images, jpegs = [], []
for n in range(24):
    im = Image.new('RGB', (320, 240), (16, 24, 32))
    d = ImageDraw.Draw(im)
    colors = ['#e03030', '#30d040', '#3040e0', '#e0c030', '#d030d0', '#30d0d0']
    for k, color in enumerate(colors):
        d.rectangle((k*54, 0, min(k*54+53, 319), 119), fill=color)
    d.rectangle((n*10 % 260, 135, n*10 % 260+55, 190), fill='#f0f0f0')
    d.text((8, 215), f'SZPI VIDEO {n:02d} / 24 - SELF GENERATED', fill='white')
    images.append(im)
    jpegs.append(jpeg_bytes(im))
clip = b''.join(jpegs)
(ASSETS/'demo-320x240-10fps.mjpeg').write_bytes(clip)

def strip_marker(data, remove):
    out = bytearray(data[:2]); pos = 2
    while pos < len(data):
        marker = data[pos+1]
        if marker == 0xda:
            out += data[pos:]; break
        length = int.from_bytes(data[pos+2:pos+4], 'big')
        if marker != remove:
            out += data[pos:pos+2+length]
        pos += 2+length
    return bytes(out)

cases = []
exe = Path(args.exe).resolve()
def case(name, data, chunk=8192, result='ok', frames=None, fail=0, stop=0, raw=False):
    inp = ASSETS/(name+'.mjpeg')
    inp.write_bytes(data)
    out = ROOT/(name+'.rgb565') if raw else None
    run = subprocess.run([str(exe), str(inp), str(chunk), str(out) if out else '-', str(fail), str(stop)], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    lines = run.stdout.decode('utf-8', errors='replace').splitlines()
    if not lines:
        raise AssertionError((name, run.returncode, 'no output'))
    record = json.loads(lines[-1])
    assert record['live'] == 0, (name, record)
    assert record['result'] == result, (name, record, run.returncode)
    if frames is not None:
        assert record['frames'] == frames, (name, record)
    expected_exit = 0 if result == 'ok' or (stop and not record['decode_error']) else 2
    assert run.returncode == expected_exit, (name, run.returncode, record)
    record['name'] = name
    cases.append(record)
    print(json.dumps(record))
    return out
raw = case('decoded', clip, frames=24, raw=True)
reference_hash = hashlib.sha256(raw.read_bytes()).hexdigest()
for chunk in (1, 2, 3, 7, 31, 4096, 8192):
    out = case(f'chunk-{chunk}', clip, chunk=chunk, frames=24, raw=True)
    assert hashlib.sha256(out.read_bytes()).hexdigest() == reference_hash
# APP 段内假 SOI / EOI 和转义字节不得分割帧。
payload = b'fake\xff\xd9middle\xff\xd8\xff\x00end'
with_app = jpegs[0][:2] + b'\xff\xe1' + (len(payload)+2).to_bytes(2,'big') + payload + jpegs[0][2:]
case('app-false-markers', with_app, chunk=1, frames=1)
case('missing-dht', strip_marker(jpegs[0], 0xc4), result='missing_dht', frames=0)
case('progressive', jpeg_bytes(images[0], True), result='unsupported_jpeg', frames=0)
case('oversized-dimensions', jpeg_bytes(Image.new('RGB', (321,240))), result='bad_dimensions', frames=0)
case('dimensions-change', jpegs[0]+jpeg_bytes(Image.new('RGB',(160,120))), result='dimensions_changed', frames=1)
case('truncated-header', jpegs[0][:9], result='truncated', frames=0)
case('truncated-scan', jpegs[0][:-2], result='truncated', frames=0)
case('trailing-byte', jpegs[0]+b'x', result='bad_stream', frames=1)
case('empty', b'', result='truncated', frames=0)
case('bad-length', b'\xff\xd8\xff\xe0\x00\x01', result='bad_stream', frames=0)
# 帧容量上限，段长度本身合法但累计帧大于 64 KiB。
case('compressed-overflow', jpegs[0][:2]+b'\xff\xe1\xff\xff'+b'x'*65533, result='frame_too_large', frames=0)
for fail in (1,2,3):
    case(f'oom-{fail}', clip, fail=fail, result='stopped', frames=0)
for n in range(10):
    case(f'cancel-{n}', clip, stop=3, result='stopped', frames=3)
# RGB565 展开后与源图作有损容差比较，并生成实际解码结果的预览。
b = raw.read_bytes()
preview = []
max_mae = 0.0
for n in range(24):
    frame = b[n*153600:(n+1)*153600]
    rgb = bytearray(320*240*3)
    for k in range(320*240):
        value = frame[2*k] | (frame[2*k+1] << 8)
        rgb[3*k] = ((value >> 11) & 31)*255//31
        rgb[3*k+1] = ((value >> 5) & 63)*255//63
        rgb[3*k+2] = (value & 31)*255//31
    im = Image.frombytes('RGB', (320,240), bytes(rgb))
    original = images[n].tobytes()
    mae = sum(abs(x-y) for x,y in zip(rgb,original))/len(rgb)
    max_mae = max(max_mae, mae)
    assert mae < 10, (n,mae)
    preview.append(im)
preview[0].save(ROOT/'decoded-preview.gif', save_all=True, append_images=preview[1:], duration=100, loop=0, optimize=False)
preview[0].save(ROOT/'decoded-first-frame.png')
report = {'cases':cases, 'case_count':len(cases), 'max_source_mae':max_mae,
          'clip_bytes':len(clip), 'max_jpeg_bytes':max(map(len,jpegs)), 'output_sha256':reference_hash,
          'decoder':'esp_jpeg1.3.2 host callback ABI bridge + source TJPGD; ESP32-S3 ROM not executed',
          'vendor_sha256':{str(p):hashlib.sha256(p.read_bytes()).hexdigest() for p in [JPEG/'jpeg_decoder.c',JPEG/'tjpgd/tjpgd.c',JPEG/'tjpgd/tjpgd.h']}}
(ROOT/'results.json').write_text(json.dumps(report,indent=2),encoding='utf-8')
print(f'PASS {len(cases)} cases; max MAE={max_mae:.4f}; output SHA256={reference_hash}')
