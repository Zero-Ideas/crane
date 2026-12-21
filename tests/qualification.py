"""Checks the qualification matrix and capability registry against decisions.md and the registered tests.
Usage: qualification.py <build dir> <ctest> [--strict]
Without --strict, gaps are reported but do not fail. With --strict (for release gating), any row that is not fully covered fails."""
import json, re, subprocess, sys
from pathlib import Path

build, ctest = sys.argv[1], sys.argv[2]
strict = "--strict" in sys.argv
root = Path(__file__).resolve().parent.parent
docs = root / "docs" / "distribution"
text = (docs / "decisions.md").read_text(encoding="utf8")
section = text[text.index("## 19."):]
rows = [l for l in section.splitlines() if l.startswith("| ") and not l.startswith("| Concurrent") and not l.startswith("| ---")]
events = [r.split("|")[1].strip() for r in rows]
matrix = json.loads((docs / "qualification.json").read_text(encoding="utf8"))["rows"]
registry = json.loads((docs / "capabilities.json").read_text(encoding="utf8"))["capabilities"]
listed = subprocess.run([ctest, "--test-dir", build, "-N"], capture_output=True, text=True, check=True).stdout
registered = set(re.findall(r"Test +#\d+: (\S+)", listed))

problems = []
if [m["event"] for m in matrix] != events:
    problems.append("the matrix does not list exactly the rows of decisions.md section 19, in order")
for m in matrix:
    if m["status"] not in ("covered", "partial", "missing"):
        problems.append(f"{m['event']}: bad status {m['status']}")
    if m["status"] != "missing" and not m["tests"]:
        problems.append(f"{m['event']}: no tests named")
    for t in m["tests"]:
        if t not in registered:
            problems.append(f"{m['event']}: test {t} is not registered")
    if m["status"] != "covered" and not m["gap"]:
        problems.append(f"{m['event']}: a gap must say what is missing")
for c in registry:
    for field in ("id", "owner", "version", "permissions", "tests", "removal"):
        if not c.get(field):
            problems.append(f"capability {c.get('id')}: missing {field}")
    for t in c["tests"]:
        if t not in registered:
            problems.append(f"capability {c['id']}: test {t} is not registered")
ids = [c["id"] for c in registry]
if len(ids) != len(set(ids)):
    problems.append("duplicate capability ids")

counts = {s: sum(m["status"] == s for m in matrix) for s in ("covered", "partial", "missing")}
print(f"{len(matrix)} section 19 rows: {counts['covered']} covered, {counts['partial']} partial, {counts['missing']} missing. {len(registry)} capabilities registered.")
for m in matrix:
    if m["status"] != "covered":
        print(f"  {m['status'].upper():8} {m['event']}: {m['gap']}")
for p in problems:
    print("PROBLEM:", p)
if problems or (strict and counts["covered"] != len(matrix)):
    sys.exit(1)
