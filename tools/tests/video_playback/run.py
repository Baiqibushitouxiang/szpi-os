"""运行 Windows 视频主机回归，保留命令、完整日志、来源和资源断言。"""
import argparse
import datetime
import difflib
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[2]
sha = lambda data: hashlib.sha256(data).hexdigest()


def write_json(path, value):
    path.write_text(json.dumps(value, ensure_ascii=False, indent=2) + '\n', encoding='utf-8')


def component_state(managed):
    """只读核对锁定版本和下载清单；不复制或修改托管组件。"""
    lock = (REPO / 'dependencies.lock').read_text(encoding='utf-8')
    records = {}
    for name in ('espressif/esp_jpeg', 'lvgl/lvgl'):
        root = managed / name.replace('/', '__')
        match = re.search(r'^  ' + re.escape(name) + r':\n    component_hash: ([0-9a-f]{64})$', lock, re.M)
        assert match and (root / '.component_hash').read_text(encoding='utf-8').strip() == match[1], name
        raw = (root / 'CHECKSUMS.json').read_bytes()
        entries = json.loads(raw)['files']
        for item in entries:
            path = root / item['path']
            data = path.read_bytes()
            assert len(data) == item['size'] and sha(data) == item['hash'], str(path)
        records[name] = {'component_hash': match[1], 'checksums_sha256': sha(raw),
                         'checked_files': len(entries), 'checked_bytes': sum(i['size'] for i in entries)}
    return records


def source_state():
    paths = ['main/apps/CMakeLists.txt', 'main/apps/app_video/app_video.c',
             'main/apps/app_video/app_video.h', 'main/apps/src/app_common.c',
             'main/services/CMakeLists.txt', 'main/services/include/svc_video.h',
             'main/services/src/svc_video.c', 'main/services/src/video_mjpeg.c',
             'main/services/src/video_mjpeg.h', 'dependencies.lock', 'handoff/sdkconfig.board-8078530f']
    return {p: sha((REPO / p).read_bytes()) for p in paths}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build', type=Path, default=REPO / 'build/video-playback')
    parser.add_argument('--managed-components', type=Path, default=REPO / 'managed_components')
    parser.add_argument('--cmake', default='cmake')
    parser.add_argument('--ninja', default='ninja')
    parser.add_argument('--vcvars', type=Path, help='可选的 vcvars64.bat；已在开发者命令行时省略')
    args = parser.parse_args()
    if os.name != 'nt':
        parser.error('本夹具需要 Windows/MSVC 真实线程；Linux IDF CI 负责目标固件构建。')
    build = args.build.resolve()
    managed = args.managed_components.resolve()
    build.mkdir(parents=True, exist_ok=False)
    env = {k.upper(): v for k, v in os.environ.items()}
    env.update(PYTHONUTF8='1', PYTHONIOENCODING='utf-8', PYTHONDONTWRITEBYTECODE='1', GIT_OPTIONAL_LOCKS='0')
    commands = []

    def run(name, argv, *, expected=0, timeout=600):
        start = datetime.datetime.now(datetime.timezone.utc).isoformat()
        result = subprocess.run([str(x) for x in argv], cwd=REPO, env=env,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=timeout)
        log = build / (name + '.log')
        log.write_bytes(result.stdout)
        commands.append({'name': name, 'argv': [str(x) for x in argv], 'cwd': str(REPO),
                         'started_at_utc': start, 'exit_code': result.returncode,
                         'log': log.name, 'log_bytes': len(result.stdout), 'log_sha256': sha(result.stdout)})
        write_json(build / 'commands.json', commands)
        print(name, 'exit=', result.returncode, flush=True)
        if result.returncode != expected:
            print(result.stdout.decode('utf-8', errors='replace')[-6000:])
            raise RuntimeError(f'{name}: expected exit {expected}, got {result.returncode}; see {log}')
        return result.stdout

    if args.vcvars:
        vcvars = args.vcvars.resolve()
        assert vcvars.is_file() and '"' not in str(vcvars) and '\n' not in str(vcvars)
        script = build / 'load-msvc.cmd'
        script.write_text('@echo off\nchcp 65001 >nul\ncall "' + vcvars.as_posix()
                          + '" >nul\nif errorlevel 1 exit /b 1\nset\n', encoding='utf-8')
        result = subprocess.run(['cmd.exe', '/d', '/c', str(script)], env=env,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=60)
        assert result.returncode == 0, result.stdout
        for line in result.stdout.decode('utf-8').splitlines():
            if '=' in line and not line.startswith('='):
                key, value = line.split('=', 1)
                env[key.upper()] = value
    assert shutil.which('cl', path=env.get('PATH')), 'Use a Visual Studio developer shell or --vcvars.'
    cmake = shutil.which(args.cmake, path=env.get('PATH')) or str(Path(args.cmake).resolve())
    ninja = shutil.which(args.ninja, path=env.get('PATH')) or str(Path(args.ninja).resolve())
    assert Path(cmake).is_file() and Path(ninja).is_file(), 'CMake and Ninja must be installed.'
    before_sources = source_state()
    before_components = component_state(managed)
    write_json(build / 'inputs-before.json', {'sources': before_sources, 'components': before_components,
                                             'python': sys.version, 'managed_components': str(managed)})
    jpeg = managed / 'espressif__esp_jpeg'
    original = (jpeg / 'jpeg_decoder.c').read_text(encoding='utf-8')
    needle = 'esp_err_t esp_jpeg_decode(esp_jpeg_image_cfg_t *cfg, esp_jpeg_image_output_t *img)'
    bridge = ('static size_t jpeg_decode_in_host_cb(JDEC *jd, uint8_t *buff, size_t nbyte)\n'
              '{\n    if (nbyte > UINT32_MAX) return 0;\n'
              '    return jpeg_decode_in_cb(jd, buff, (unsigned int)nbyte);\n}\n\n')
    call = 'jd_prepare(&JDEC, jpeg_decode_in_cb, workbuf, workbuf_size, cfg)'
    assert original.count(needle) == original.count(call) == 1
    adapted = original.replace(needle, bridge + needle).replace(call, call.replace('jpeg_decode_in_cb', 'jpeg_decode_in_host_cb'))
    wrapper = build / 'jpeg_decoder_host.c'
    wrapper.write_text(adapted, encoding='utf-8', newline='\n')
    (build / 'jpeg-host-adapter.patch').write_text(''.join(difflib.unified_diff(
        original.splitlines(True), adapted.splitlines(True), fromfile='original/jpeg_decoder.c',
        tofile='generated/jpeg_decoder_host.c')), encoding='utf-8', newline='\n')
    run('configure', [cmake, '-S', HERE, '-B', build / 'cmake', '-G', 'Ninja',
                      f'-DCMAKE_MAKE_PROGRAM={Path(ninja).as_posix()}', '-DCMAKE_BUILD_TYPE=Debug',
                      f'-DSZPI_MANAGED_COMPONENTS={managed.as_posix()}',
                      f'-DSZPI_JPEG_HOST_WRAPPER={wrapper.as_posix()}'])
    run('build', [cmake, '--build', build / 'cmake', '--parallel', '2', '--target',
                  'video_parser', 'video_service', 'video_app'])
    binaries = {name: build / 'cmake' / (name + '.exe') for name in ('video_parser', 'video_service', 'video_app')}
    run('parser', [sys.executable, HERE / 'parser_cases.py', '--exe', binaries['video_parser'],
                   '--out', build / 'parser', '--jpeg-source', jpeg])
    parser_results = json.loads((build / 'parser/results.json').read_text(encoding='utf-8'))
    assert parser_results['case_count'] == 32 and all(case['live'] == 0 for case in parser_results['cases'])
    assets = build / 'parser/assets'
    demo = assets / 'demo-320x240-10fps.mjpeg'
    bad = assets / 'oversized-dimensions.mjpeg'
    service_text = run('service', [binaries['video_service'], demo, bad], timeout=120).decode('utf-8')
    service_names = re.findall(r'PASS ([A-Za-z0-9_]+) live=', service_text)
    assert len(service_names) == 35 and 'PASS total=35' in service_text
    empty = assets / 'empty.mjpeg'
    assert empty.stat().st_size == 0
    app_text = run('app', [binaries['video_app'], demo, bad, build / 'parser/decoded.rgb565',
                           'candidate', empty], timeout=120).decode('utf-8')
    app_names = re.findall(r'PASS ([A-Za-z0-9_]+) live=', app_text)
    assert len(app_names) == 16 and 'PASS App total=16' in app_text
    after_sources = source_state()
    after_components = component_state(managed)
    assert before_sources == after_sources and before_components == after_components
    write_json(build / 'inputs-after.json', {'sources': after_sources, 'components': after_components})
    write_json(build / 'results.json', {
        'status': 'passed', 'parser_cases': 32, 'service_cases': service_names, 'app_cases': app_names,
        'source_sha256': after_sources, 'components': after_components,
        'source_and_components_unchanged': True, 'local_idf_build': False, 'hardware_tested': False,
        'decoder': 'host callback ABI bridge + source TJPGD; ESP32-S3 ROM not executed',
        'binaries': {name: {'path': str(path), 'bytes': path.stat().st_size, 'sha256': sha(path.read_bytes())}
                     for name, path in binaries.items()},
        'decoder_wrapper_sha256': sha(wrapper.read_bytes()),
        'raw_reference_sha256': parser_results['output_sha256'],
        'command_count': len(commands), 'commands_sha256': sha((build / 'commands.json').read_bytes())})
    print('PASS parser=32 Service=35 App=16; source/components unchanged', flush=True)


if __name__ == '__main__':
    main()
