"""Exercise the actual catalog and launch functions with a deterministic task scheduler."""
from pathlib import Path
import subprocess
import sys
import tempfile

exe, packages = Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve()
header = b"-- @id demo\n-- @version 1\n-- @api 1\n-- @name demo\n-- @perm file\n"
program = b"assert(file and sys and ui and not net); observed()\n"
with tempfile.TemporaryDirectory() as td:
    path = Path(td, "apps/demo/main.lua")
    path.parent.mkdir(parents=True)
    for mode in ("replace", "pending_stop", "compile_stop", "no_task", "no_state", "no_queue",
                 "lib_error", "busy", "syntax", "runtime", "invalid", "self_exit", "plain", "plain_legacy"):
        body = {"syntax": b"local = )", "runtime": b"error('runtime')", "self_exit": b"test_exit()"}.get(mode, program)
        data = (header + body).replace(b"\n", b"\r\n")
        if mode == "invalid":
            data = data.replace(b"@perm file", b"@perm unknown")
        if mode == "plain_legacy":
            data = b"assert(file and net); observed()"
        path.write_bytes(b"\xef\xbb\xbf" + data)
        subprocess.run([exe, mode, "demo"], cwd=td, check=True)
    for package in packages.glob("*.szapp"):
        entry = Path(td, "apps") / package.stem / "main.lua"
        entry.parent.mkdir(exist_ok=True)
        entry.write_bytes(package.read_bytes())
        subprocess.run([exe, "compile_stop", package.stem], cwd=td, check=True)
print("PASS single read, permissions, live-state compile, ownership, cancellation and ordinary scripts")
