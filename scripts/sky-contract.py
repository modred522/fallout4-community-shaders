"""The physical sky's contract (weather framework W3; features/Atmosphere/SkyContract.toml).

The renderer reads the weather core's description, the sun and moon, and the camera; it does not read weather records,
the game's own light or authored colours. Each rule in the ledger names one of those sources by the identifiers that
carry it, and lists, per file, how many uses are still allowed: legacy paths with the W3 step that removes them, and
the few permanent exceptions with their reason. Comments and string literals do not count.

The ledger is a ratchet: a use the ledger does not allow fails (a new patch), and a file with fewer uses than the ledger
also fails until the ledger is lowered to match, so the list of legacy paths only shrinks.

python scripts/sky-contract.py            check (exit 1 on any difference)
python scripts/sky-contract.py --report   the counts as they are, per rule and file
"""
import pathlib
import re
import sys
import tomllib

ROOT = pathlib.Path(__file__).resolve().parent.parent
LEDGER = ROOT / "features" / "Atmosphere" / "SkyContract.toml"
SUFFIXES = {".cpp", ".h", ".hlsl", ".hlsli"}


def strip(text):
    """The source without comments and string or character literals (each replaced by a space)."""
    out, i, n = [], 0, len(text)
    while i < n:
        c = text[i]
        if text.startswith("//", i):
            end = text.find("\n", i)
            i = n if end < 0 else end
        elif text.startswith("/*", i):
            end = text.find("*/", i + 2)
            i = n if end < 0 else end + 2
            out.append(" ")
        elif c == "R" and text.startswith('R"', i) and (i == 0 or not (text[i - 1].isalnum() or text[i - 1] == "_")):
            open_paren = text.find("(", i + 2)
            delimiter = text[i + 2:open_paren]
            end = text.find(")" + delimiter + '"', open_paren + 1)
            i = n if end < 0 else end + len(delimiter) + 2
            out.append(" ")
        elif c in "\"'":
            j = i + 1
            while j < n and text[j] != c:
                j += 2 if text[j] == "\\" else 1
            i = j + 1
            out.append(" ")
        else:
            out.append(c)
            i += 1
    return "".join(out)


def files_in(scope):
    for entry in scope:
        path = ROOT / entry
        if path.is_file():
            yield path
        else:
            yield from sorted(p for p in path.rglob("*") if p.suffix in SUFFIXES)


def counts(ledger):
    """{rule id: {file relative to the rule's base: uses}} for the files in scope."""
    base_scope = ledger["scope"]
    cache = {}
    result = {}
    for rule in ledger["rule"]:
        pattern = re.compile(rule["pattern"])
        found = {}
        for path in files_in(rule.get("scope", base_scope)):
            if path not in cache:
                cache[path] = strip(path.read_text(encoding="utf-8", errors="replace"))
            uses = len(pattern.findall(cache[path]))
            if uses:
                found[path.relative_to(ROOT).as_posix()] = uses
        result[rule["id"]] = found
    return result


def main():
    ledger = tomllib.loads(LEDGER.read_text(encoding="utf-8"))
    found = counts(ledger)
    if "--report" in sys.argv:
        for rule in ledger["rule"]:
            print(f"[{rule['id']}] {sum(found[rule['id']].values())}")
            for path, uses in sorted(found[rule["id"]].items()):
                print(f"  {path} = {uses}")
        return 0
    problems = []
    for rule in ledger["rule"]:
        allowed = {}
        for table in ("legacy", "keep"):
            for path, uses in rule.get(table, {}).items():
                allowed[path] = allowed.get(path, 0) + uses
        actual = found[rule["id"]]
        for path in sorted(set(allowed) | set(actual)):
            have, may = actual.get(path, 0), allowed.get(path, 0)
            if have > may:
                problems.append(f"[{rule['id']}] {path}: {have} uses, the ledger allows {may}. {rule['what']} is not a source "
                                f"of the physical sky; take the value from the description or the model instead.")
            elif have < may:
                name = LEDGER.relative_to(ROOT).as_posix() if LEDGER.is_relative_to(ROOT) else str(LEDGER)
                problems.append(f"[{rule['id']}] {path}: {have} uses, the ledger still allows {may}: lower it in {name} "
                                f"(the ledger only shrinks).")
    legacy = sum(sum(rule.get("legacy", {}).values()) for rule in ledger["rule"])
    keep = sum(sum(rule.get("keep", {}).values()) for rule in ledger["rule"])
    if problems:
        print("\n".join(problems))
        print(f"sky contract: {len(problems)} difference(s)")
        return 1
    print(f"sky contract: ok ({legacy} legacy uses left to replace, {keep} kept by design, in {len(ledger['rule'])} rules)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
