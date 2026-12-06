"""真实文件工作流；每个用例的一切写入均在独立临时目录内。"""
from pathlib import Path
import gzip
import hashlib
import subprocess
import sys
from tempfile import TemporaryDirectory

exe, sources, mode = sys.argv[1:]
source = {p.name: p.read_bytes() for p in Path(sources).glob("*.szapp")}
allowed = ("pantry", "splitbill", "nonogram", "habit", "loanbook", "mastermind")


def run(root, action="seed", fault="ok", code=0, message=None):
    p = subprocess.run([exe, action, fault], cwd=root, capture_output=True, text=True)
    assert p.returncode == code, (action, fault, p.returncode, p.stderr)
    if message:
        assert message in p.stderr, (message, p.stderr)


def snapshot(path):
    return {p.name: p.read_bytes() for p in path.iterdir() if p.is_file()}


with TemporaryDirectory() as folder:
    root = Path(folder)
    packages = root / "packages"
    run(root)
    assert snapshot(packages) == source
    run(root)
    original = source["pantry.szapp"]
    for damaged, offset in [(original[:-1], len(original)-1), (original+b"x", len(original)),
                            (original[:4098]+bytes([original[4098]^1])+original[4099:], 4098)]:
        (packages/"pantry.szapp").write_bytes(damaged)
        run(root, code=1, message=f"offset={offset}")
        assert (packages/"pantry.szapp").read_bytes() == damaged
    if mode == "normal":
        run(root, "repair", code=2)
    else:
        # 六包独立完成；赛事两端均属未知版本，修复入口汇总返回错误。
        for path in packages.iterdir():
            path.write_bytes(b"first import:" + path.name.encode())
        installed = root / "apps" / "tournament" / "main.lua"
        installed.parent.mkdir(parents=True)
        installed.write_bytes(b"installed user data")
        (packages/"pantry.first-1.bak").write_bytes(b"previous backup")
        (packages/"pantry.seed-1.part").write_bytes(b"foreign temporary")
        before = snapshot(packages)
        run(root, "repair", code=1)
        after = before.copy()
        for id in allowed:
            name = id+".szapp"
            n = 2 if id=="pantry" else 1
            after[f"{id}.first-{n}.bak"] = before[name]
            after[name] = source[name]
        assert snapshot(packages) == after
        run(root, "repair", code=1)
        assert snapshot(packages) == after and installed.read_bytes() == b"installed user data"

for fault in ("short", "syncfail", "closefail", "corrupt", "oom", "publishfail", "race", "readfail"):
    action = "seed" if mode == "normal" else "repair"
    with TemporaryDirectory() as folder:
        root = Path(folder)
        packages = root / "packages"
        packages.mkdir()
        target = packages/"pantry.szapp"
        existing = action == "repair" or fault == "readfail"
        if existing:
            target.write_bytes(b"keep me")
        message = "offset=4107" if fault == "corrupt" else None
        run(root, action, fault, code=1, message=message)
        if fault == "race":
            assert target.read_bytes() == b"new owner"
            if action == "repair":
                assert (packages/"pantry.first-1.bak").read_bytes() == b"keep me"
        elif existing:
            assert target.read_bytes() == b"keep me"
            assert not list(packages.glob("pantry.first-*.bak"))
        else:
            assert not target.exists()
        assert not list(packages.glob("*.part"))
if mode == "repair":
    legacy = gzip.decompress(Path(__file__).with_name("tournament-first.gz").read_bytes())
    assert hashlib.sha256(legacy).hexdigest() == "bf78220e52a4499f82fb7a8c63c26013580e40276c5170eb19df056aead30881"
    latest = source["tournament.szapp"]
    other = legacy[:-1] + bytes([legacy[-1]^1])
    for left in (legacy, latest, other, None):
        for right in (legacy, latest, other, None):
            with TemporaryDirectory() as folder:
                root = Path(folder)
                run(root)
                target = root/"packages/tournament.szapp"
                entry = root/"apps/tournament/main.lua"
                entry.parent.mkdir(parents=True)
                target.unlink()
                for path, data in ((target, left), (entry, right)):
                    if data is not None:
                        path.write_bytes(data)
                before = {p: p.read_bytes() for p in root.rglob("*") if p.is_file()}
                ok = left in (legacy, latest) and right in (legacy, latest)
                run(root, "repair", code=0 if ok else 1)
                if ok:
                    for path, name in ((target, "tournament"), (entry, "main")):
                        if before[path] == legacy:
                            before[path.with_name(name+".first-1.bak")] = legacy
                            before[path] = latest
                    run(root, "repair")
                assert {p:p.read_bytes() for p in root.rglob("*") if p.is_file()} == before
    for fault in ("entrycorrupt", "entrybackupfail", "entrypublishfail", "entryrace"):
        with TemporaryDirectory() as folder:
            root = Path(folder)
            run(root)
            target = root/"packages/tournament.szapp"
            entry = root/"apps/tournament/main.lua"
            entry.parent.mkdir(parents=True)
            for path, prefix in ((target, "tournament"), (entry, "main")):
                path.write_bytes(legacy)
                path.with_name(prefix+".first-1.bak").write_bytes(b"retained")
            run(root, "repair", fault, code=1)
            assert not list(root.rglob("*.part"))
            assert all(p.read_bytes()==b"retained" for p in root.rglob("*.first-1.bak"))
            if fault in ("entrycorrupt", "entrybackupfail"):
                assert entry.read_bytes()==target.read_bytes()==legacy
                assert not list(root.rglob("*.first-2.bak"))
            else:
                assert target.read_bytes()==latest and target.with_name("tournament.first-2.bak").read_bytes()==legacy
                if fault=="entryrace":
                    assert entry.read_bytes()==b"external" and entry.with_name("main.first-2.bak").read_bytes()==legacy
                else:
                    assert entry.read_bytes()==legacy
                    run(root, "repair")
                    assert target.read_bytes()==entry.read_bytes()==latest
print(mode, "bundle workflows passed")
