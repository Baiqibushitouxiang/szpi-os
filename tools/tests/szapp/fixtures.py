"""Run the catalog core against a private directory and the project's actual Lua parser."""
from pathlib import Path
import os
import shutil
import subprocess
import sys
import tempfile

exe = Path(sys.argv[1]).resolve()
bundled = Path(sys.argv[2]).resolve()
header = b"-- @id demo\n-- @version 1\n-- @api 1\n-- @name " + "测试".encode() + b"\n-- @perm file, sys\n"
valid = header + b"error('install must never execute me')\n"
with tempfile.TemporaryDirectory() as td:
    root = Path(td)
    source = root / "packages"
    source.mkdir()
    app = root / "apps" / "demo"
    app.mkdir(parents=True)
    data = app / "data.txt"
    data.write_bytes(b"private")
    part = app / ".install-00000001.part"
    part.write_bytes(b"from earlier boot")
    package = source / "demo.szapp"
    entry = app / "main.lua"

    def run(action, package_id="demo"):
        subprocess.run([str(exe), action, package_id], cwd=root, check=True)

    for content in [valid, valid.replace(b"\n", b"\r\n"), b"\xef\xbb\xbf" + valid]:
        package.write_bytes(content)
        run("install")
        assert entry.read_bytes() == content and part.read_bytes() == b"from earlier boot"
        run("remove")
        assert data.read_bytes() == b"private" and not entry.exists()

    for bad in [b"", b"x"*65537, valid+b"\0", valid+b"\xff", valid+b"\xed\xa0\x80",
                valid.replace(b"demo", b"other"), valid.replace(b"@id", b"@id2"),
                valid.replace(b"@api 1", b"@api 2"), valid.replace(b"@version 1", b"@version 0"),
                valid.replace(b"@version 1", b"@version 4294967296"), valid.replace(b"file, sys", b"file,"),
                valid.replace(b"file, sys", b"alien"), valid.replace(b"file, sys", b"file,file"),
                valid.replace(b"-- @perm file, sys\n", b""), valid.replace(b"-- @perm", b"-- example @perm net\n-- @perm"),
                valid.replace(b"-- @id demo", b"-- @id demo\n-- @id demo"), b"--\n"*20+valid,
                header+b"local = )", valid.replace(b"@name ", b"@name "+b"a"*64)]:
        package.write_bytes(bad)
        run("reject")
        assert not entry.exists() and part.read_bytes() == b"from earlier boot"

    package.write_bytes(valid)
    for bad_id in ["", "..", "../demo", "Demo", "a/b", "a\\b", "a:b", ".abc", "a.b", "con", "com1", "a"*33]:
        run("reject", bad_id)
    entry.write_bytes(b"existing unrelated file")
    run("locked")
    assert entry.read_bytes() == b"existing unrelated file"
    entry.unlink()

    # POSIX mounts can contain links; FAT has no symbolic links.
    if os.name != "nt":
        original = root / "outside"
        original.write_bytes(valid)
        package.unlink()
        package.symlink_to(original)
        run("reject")
        assert not entry.exists()
        package.unlink()
        package.write_bytes(valid)
        entry.symlink_to(original)
        run("reject")
        assert original.read_bytes() == valid
        entry.unlink()
    for path in sorted(bundled.glob("*.szapp")):
        shutil.copyfile(path, source / path.name)
        run("install", path.stem)
        assert (root/"apps"/path.stem/"main.lua").read_bytes() == path.read_bytes()
        run("remove", path.stem)
    # Creation order differs from the desktop order. Two output slots must still retain
    # the first two IDs after examining the entire set and skipping invalid entries.
    for item_id in ("zulu", "beta", "alpha"):
        folder = root / "apps" / item_id
        folder.mkdir()
        (folder / "main.lua").write_bytes(valid.replace(b"@id demo\n", b"@id " + item_id.encode() + b"\n"))
    bad_dir = root / "apps" / "aardvark"
    bad_dir.mkdir()
    (bad_dir / "main.lua").write_bytes(valid)  # mismatched ID
    run("list", "3")
    print("PASS: package lifecycle, bounded listing, all bundled apps, validation, occupied entry and user data")

with tempfile.TemporaryDirectory() as td:
    root = Path(td)
    apps = root / "apps"
    for index in reversed(range(100)):
        name = f"scale-{index:03}"
        folder = apps / name
        folder.mkdir(parents=True)
        body = valid.replace(b"@id demo\n", f"@id {name}\n".encode())
        if index == 17:
            target = root / "lab" / name
            target.mkdir(parents=True)
            (folder / ".szapp-link").write_bytes(f"SZAPP-DIR-1\n/sdcard/lab/{name}\n".encode())
            (target / "main.lua").write_bytes(b"-- @layout directory\n" + body)
        else:
            if index == 1:
                body = (b"\xef\xbb\xbf" + body).ljust(65536, b" ")
            (folder / "main.lua").write_bytes(body)
    (apps / "a-regular-file").write_bytes(valid)
    for name in ("bad-conflict", "bad-size", "bad-head", "bad-type"):
        (apps / name).mkdir()
    (apps / "bad-conflict" / "main.lua").write_bytes(valid)
    (apps / "bad-conflict" / ".szapp-link").write_bytes(b"invalid")
    (apps / "bad-size" / "main.lua").write_bytes(b"x" * 65537)
    (apps / "bad-head" / "main.lua").write_bytes(b"\xef\xbb\xbf" + b" " * 4096)
    (apps / "bad-type" / "main.lua").mkdir()
    subprocess.run([str(exe), "scan-scale", "100"], cwd=root, check=True)
    print("PASS: 100 isolated apps, exact first 64 IDs, linked app, BOM, bounds, and conflicting paths")
