#!/usr/bin/env python3
"""THE RULE FOR A DRIVE SCRIPT THAT NEEDS PLUGIN MODULES (src/slint/tests/drive_modules.hpp, docs/slint-drive-tests.md).

A window test must go red for a fault and for nothing else, so a script carries what it needs:

  * every plugin module it drives is declared in its header, with its version:  #! plugins=<id>@<x.y.z>[,<id>@<x.y.z>...]
    (the line may be repeated). "all" and a bare id are not declarations: what they mean depends on the machine's folder.
  * every module file named by the script, its restart script, its settings seed or its patch document is one of the declared ones.
  * a script that expects modules to be loaded (state kit.plugins == N, N > 0) declares them, and N is the number it declares.
  * no setting is read by its number among all plugins' settings (fact.plugin.setting.<N>): the number moves when another plugin is
    fitted. Read it by module and key: state pluginSetting.<catalogue id>.<key>.

Run with --check (the ctest slint_drive_declarations); --selftest proves each rule rejects a script that breaks it.

SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
"""
import pathlib
import re
import sys

DRIVE = pathlib.Path(__file__).resolve().parent.parent / "src" / "slint" / "tests" / "drive"
MODULE_FILE = re.compile(r"([A-Za-z0-9][A-Za-z0-9_-]*?)-(\d+\.\d+\.\d+)-abi3-(?:win-x64\.dll|linux-x64\.so|linux-arm64\.so)")
DECLARATION = re.compile(r"^([A-Za-z0-9][A-Za-z0-9_-]*)@(\d+\.\d+\.\d+)$")


def header_values(text, key):
    out = []
    for line in text.splitlines():
        if line.startswith("#!"):
            out += [tok.split("=", 1)[1] for tok in line[2:].split() if tok.startswith(key + "=")]
    return out


def steps_only(text):
    """The script without its comment text: a '#' starts a comment unless it is inside a quoted string. Header lines are dropped."""
    out = []
    for line in text.splitlines():
        quoted = False
        end = len(line)
        i = 0
        while i < len(line):
            c = line[i]
            if c == "\\" and quoted:
                i += 2
                continue
            if c == '"':
                quoted = not quoted
            elif c == "#" and not quoted and not (i and line[i - 1] == '"'):
                end = i
                break
            i += 1
        out.append(line[:end])
    return "\n".join(out)


def check_script(name, text, extra_texts):
    """The broken rules of one script, as sentences. `extra_texts` is [(what, text)] of its restart script, seed and patch document."""
    bad = []
    declared = {}
    for value in header_values(text, "plugins"):
        for entry in value.split(","):
            if not entry:
                continue
            m = DECLARATION.match(entry)
            if not m:
                bad.append(f'{name}: plugins entry "{entry}" is not <id>@<x.y.z>')
                continue
            if m.group(1) in declared and declared[m.group(1)] != m.group(2):
                bad.append(f"{name}: {m.group(1)} is declared at two versions")
            declared[m.group(1)] = m.group(2)
    # `absent=<id>@<x.y.z>`: a module the script names on purpose and does NOT fit (a patch document that holds a decoder whose plugin file an update removed: the
    # test is that the window says which plugin it needs). Named, so that the rule that every named module is declared still holds; not fitted, so it is not in `declared`.
    absent = {}
    for value in header_values(text, "absent"):
        for entry in value.split(","):
            m = DECLARATION.match(entry)
            if not m:
                bad.append(f'{name}: absent entry "{entry}" is not <id>@<x.y.z>')
                continue
            if m.group(1) in declared:
                bad.append(f"{name}: {m.group(1)} is both declared and absent")
            absent[m.group(1)] = m.group(2)
    steps = steps_only(text)
    # open=module:<file> sits in the header line, which steps_only drops: it is a module the script drives too
    named = [("the header", t) for t in header_values(text, "open")]
    named += [("a step", steps)] + [(what, t if what != "its restart script" else steps_only(t)) for what, t in extra_texts]
    for what, t in named:
        for mid, ver in sorted(set(MODULE_FILE.findall(t))):
            if declared.get(mid) != ver and absent.get(mid) != ver:
                bad.append(f"{name}: {what} names the module {mid} {ver}, which the header does not declare (plugins={mid}@{ver})")
    all_steps = steps + "\n" + "\n".join(steps_only(t) for what, t in extra_texts if what == "its restart script")
    for n in sorted(set(re.findall(r"\bstate\s+kit\.plugins\s*==\s*(\d+)", all_steps))):
        if int(n) != len(declared):
            bad.append(f"{name}: expects {n} loaded module(s) and declares {len(declared)}")
    if not declared and re.search(r"\bstate\s+kit\.plugins\s*(?:>=\s*[1-9]|>\s*\d)", all_steps):
        bad.append(f"{name}: expects loaded modules and declares none")
    for n in sorted(set(re.findall(r"\bfact\.plugin\.setting\.(\d+)", all_steps))):
        bad.append(f"{name}: reads a setting by its number among all plugins (fact.plugin.setting.{n}); use pluginSetting.<id>.<key>")
    return bad


def read(path):
    return path.read_text(encoding="utf-8", errors="replace")


def check_tree(drive):
    bad = []
    scripts = sorted(drive.glob("*.txt"))
    for script in scripts:
        text = read(script)
        extra = []
        for key, folder, what in (("restart", "restart", "its restart script"), ("config", "fixtures", "its settings seed"), ("patchdoc", "fixtures", "its patch document")):
            for value in header_values(text, key):
                path = drive / folder / value
                if path.is_file():
                    extra.append((what, read(path)))
        bad += check_script(script.stem, text, extra)
    return len(scripts), bad


def selftest():
    good = '#! plugins=hfdl-decoder@0.2.4 open=module:hfdl-decoder-0.2.4-abi3-win-x64.dll\n10 state kit.plugins == 1\n+1 click "x#1"  # fact.plugin.setting.9 in a comment\n'
    cases = [
        ("good", good, [], 0),
        ("all", "#! plugins=all\n10 dump\n", [], 1),
        ("bare id", "#! plugins=hfdl-decoder\n10 dump\n", [], 1),
        ("undeclared in header", "#! open=module:hfdl-decoder-0.2.4-abi3-win-x64.dll\n", [], 1),
        ("other version", "#! plugins=a@1.0.0\n10 click \"a-1.2.0-abi3-win-x64.dll\"\n", [], 1),
        ("undeclared in seed", "#! plugins=a@1.0.0\n", [("its settings seed", '"b-1.0.0-abi3-win-x64.dll"')], 1),
        ("count", "#! plugins=a@1.0.0\n10 state kit.plugins == 43\n", [], 1),
        ("none declared", "10 state kit.plugins >= 1\n", [], 1),
        ("numbered setting", "#! plugins=a@1.0.0\n10 state fact.plugin.setting.26 contains x\n", [], 1),
        ("absent on purpose", "#! absent=a@1.0.0\n", [("its patch document", '"a-1.0.0-abi3-win-x64.dll"')], 0),
        ("absent at another version", "#! absent=a@1.0.0\n", [("its patch document", '"a-1.2.0-abi3-win-x64.dll"')], 1),
        ("absent and declared", "#! plugins=a@1.0.0 absent=a@1.0.0\n", [], 1),
        ("absent without a version", "#! absent=a\n", [], 1),
    ]
    failed = 0
    for label, text, extra, want in cases:
        got = check_script(label, text, extra)
        if len(got) != want:
            failed += 1
            print(f"FAIL selftest {label}: wanted {want} finding(s), got {got}")
    print(f"slint_drive_declarations selftest: {len(cases)} cases, {failed} failed")
    return 1 if failed else 0


def main(argv):
    if "--selftest" in argv:
        return selftest()
    count, bad = check_tree(DRIVE)
    for line in bad:
        print("FAIL " + line)
    print(f"slint_drive_declarations: {count} scripts, {len(bad)} finding(s)")
    if count == 0:
        return 1
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
