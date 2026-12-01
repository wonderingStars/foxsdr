#!/usr/bin/env python3
"""THE SOURCE FOLDER OF THE WINDOW TESTS (docs/slint-drive-tests.md): every plugin module the drive scripts declare, gathered from a clone of the
public plugin catalogue into one folder, to be named by FOXSDR_DRIVE_PLUGINS_DIR.

A script declares exact versions, and the catalogue's folder does not keep them: publishing a new version can remove the one before it (2026-12-01:
seven modules, while the lane that wrote this was running its tests). Git keeps them, so a module the clone's plugins/ folder no longer holds is taken
from the clone's history. The clone is only read: nothing is checked out, fetched or written in it. Nothing is downloaded.

    py -3.14 -I tools/slint_drive_modules.py --catalogue <clone> --out <folder> [--platform win-x64|linux-x64|linux-arm64]

Exit 0 when every declared module is in the folder; 1 when one is in neither the clone's folder nor its history (each is named).
--selftest builds a throwaway catalogue in a temporary folder and proves both ways of finding a module, and the failure.

SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""
import argparse
import pathlib
import re
import subprocess
import sys
import tempfile

DRIVE = pathlib.Path(__file__).resolve().parent.parent / "src" / "slint" / "tests" / "drive"
DECLARED = re.compile(r"([A-Za-z0-9][A-Za-z0-9_-]*)@(\d+\.\d+\.\d+)")


def declared(drive):
    """Every (id, version) a drive script declares, the build's own fixture modules left out (pluginsdir=fixture)."""
    out = set()
    for script in sorted(drive.glob("*.txt")):
        header = " ".join(line[2:] for line in script.read_text(encoding="utf-8", errors="replace").splitlines() if line.startswith("#!"))
        tokens = header.split()
        if "pluginsdir=fixture" in tokens:
            continue
        for tok in tokens:
            if tok.startswith("plugins="):
                out |= set(DECLARED.findall(tok[len("plugins="):]))
    return sorted(out)


def git(repo, *args):
    return subprocess.run(["git", "-C", str(repo), *args], capture_output=True)


def from_history(repo, path):
    """The bytes of `path` as the newest commit that held it had them, or None."""
    log = git(repo, "log", "--all", "--format=%H", "--", path)
    if log.returncode != 0:
        return None
    for commit in log.stdout.decode().split():
        for where in (commit, commit + "^"):   # the commit that removed it holds it only in its parent
            blob = git(repo, "cat-file", "blob", f"{where}:{path}")
            if blob.returncode == 0:
                return blob.stdout
    return None


def gather(modules, catalogue, out, platform):
    tail = f"-abi3-{platform}." + ("dll" if platform.startswith("win") else "so")
    out.mkdir(parents=True, exist_ok=True)
    present, recovered, missing = 0, [], []
    for mid, version in modules:
        name = f"{mid}-{version}{tail}"
        held = catalogue / "plugins" / name
        if held.is_file():
            (out / name).write_bytes(held.read_bytes())
            present += 1
            continue
        data = from_history(catalogue, "plugins/" + name)
        if data is None:
            missing.append(name)
        else:
            (out / name).write_bytes(data)
            recovered.append(name)
    return present, recovered, missing


def selftest():
    failed = []
    with tempfile.TemporaryDirectory() as tmp:
        root = pathlib.Path(tmp)
        repo, drive, out = root / "catalogue", root / "drive", root / "out"
        (repo / "plugins").mkdir(parents=True)
        drive.mkdir()
        who = ["-c", "user.name=selftest", "-c", "user.email=selftest@example.invalid", "-c", "commit.gpgsign=false", "-c", "core.autocrlf=false"]

        def commit(message):
            for args in (["add", "-A"], ["commit", "-q", "-m", message]):
                r = git(repo, *who, *args)
                if r.returncode != 0:
                    raise RuntimeError(r.stderr.decode(errors="replace"))

        if git(repo, "init", "-q").returncode != 0:
            print("FAIL selftest: git init")
            return 1
        (repo / "plugins" / "a-1.0.0-abi3-win-x64.dll").write_bytes(b"MZ\r\n\0old")
        commit("publish a 1.0.0")
        (repo / "plugins" / "a-1.0.0-abi3-win-x64.dll").unlink()
        (repo / "plugins" / "a-1.1.0-abi3-win-x64.dll").write_bytes(b"MZ\r\n\0new")
        commit("publish a 1.1.0, remove 1.0.0")
        (drive / "one.txt").write_text("#! frames=1 plugins=a@1.0.0,a@1.1.0\n10 dump\n", encoding="utf-8")
        (drive / "fix.txt").write_text("#! pluginsdir=fixture plugins=z@9.0.0\n10 dump\n", encoding="utf-8")
        (drive / "two.txt").write_text("#! plugins=b@2.0.0\n", encoding="utf-8")
        want = [("a", "1.0.0"), ("a", "1.1.0"), ("b", "2.0.0")]
        if declared(drive) != want:
            failed.append(f"declarations read as {declared(drive)}")
        head = git(repo, "rev-parse", "HEAD").stdout
        present, recovered, missing = gather(declared(drive), repo, out, "win-x64")
        if (present, recovered, missing) != (1, ["a-1.0.0-abi3-win-x64.dll"], ["b-2.0.0-abi3-win-x64.dll"]):
            failed.append(f"gather said {(present, recovered, missing)}")
        old = out / "a-1.0.0-abi3-win-x64.dll"
        if not old.is_file() or old.read_bytes() != b"MZ\r\n\0old":
            failed.append("the removed module did not come back byte for byte")
        if git(repo, "status", "--porcelain").stdout or git(repo, "rev-parse", "HEAD").stdout != head:
            failed.append("the catalogue clone was changed")
    for line in failed:
        print("FAIL selftest: " + line)
    print(f"slint_drive_modules selftest: 4 checks, {len(failed)} failed")
    return 1 if failed else 0


def main(argv):
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--catalogue", type=pathlib.Path, help="a clone of the public plugin catalogue (read only)")
    ap.add_argument("--out", type=pathlib.Path, help="the folder to gather the declared modules into")
    ap.add_argument("--platform", default="win-x64", choices=["win-x64", "linux-x64", "linux-arm64"])
    ap.add_argument("--selftest", action="store_true")
    args = ap.parse_args(argv)
    if args.selftest:
        return selftest()
    if args.catalogue is None or args.out is None:
        ap.error("--catalogue and --out are both needed")
    if not (args.catalogue / "plugins").is_dir():
        print(f"{args.catalogue} holds no plugins/ folder: it is not a clone of the catalogue")
        return 1
    modules = declared(DRIVE)
    present, recovered, missing = gather(modules, args.catalogue, args.out, args.platform)
    for name in recovered:
        print("from the catalogue's history: " + name)
    for name in missing:
        print("MISSING (neither in plugins/ nor in the history): " + name)
    print(f"{len(modules)} declared module(s): {present} from plugins/, {len(recovered)} from the history, {len(missing)} missing; folder {args.out}")
    return 1 if missing or not modules else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
