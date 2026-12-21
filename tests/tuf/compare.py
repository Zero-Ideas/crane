"""Compare crane_tuf_replay output with the python-tuf reference observations in cases.json."""
import json, subprocess, sys
from pathlib import Path

replay, export = str(Path(sys.argv[1]).resolve()), Path(sys.argv[2])
reference = json.loads((export / "cases.json").read_text())
native = json.loads(subprocess.run([replay, str(export)], capture_output=True, text=True, check=True).stdout)
bad = 0
for ref, got in zip(reference, native):
    same = ref["result"] == got["result"] and ref["stage"] == got["stage"] and ref["versions"] == got["versions"]
    print(("ok   " if same else "DIFF ") + ref["case"].ljust(26), "python:", ref["result"], ref["versions"],
          "" if same else f"| native: {got['result']} {got['stage']} {got['versions']}")
    if ref["requests"] != got["requests"]:
        print("     request trace differs (informational):", ref["requests"], "vs", got["requests"])
    bad += not same
assert len(reference) == len(native), "case count differs"
sys.exit(1 if bad else 0)
