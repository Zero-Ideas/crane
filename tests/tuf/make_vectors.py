"""Regenerate canonical-vectors.json with the reference encoder (run with the .venv-tuf interpreter)."""
import json
from pathlib import Path
from securesystemslib.formats import encode_canonical

inputs = [
    '{"b":1,"a":{"z":[3,2,1],"y":null},"c":true}',
    '{"unknown":{"nested":{"k":"v","a":[{"x":1,"b":2}]}},"_type":"root","version":1}',
    '{"q":"say \\"hi\\"","bs":"a\\\\b","u":"\\u00e9\\u6771\\ud83d\\ude00","ctl":"line\\nbreak\\ttab\\u0001"}',
    '{"neg":-5,"zero":0,"big":9007199254740993,"f":false,"e":"","k\\u00e9":1,"K":2,"a":3}',
]
vectors = [{"input": text, "canonical": encode_canonical(json.loads(text))} for text in inputs]
out = Path(__file__).with_name("canonical-vectors.json")
out.write_text(json.dumps({"generator": "securesystemslib encode_canonical, python-tuf 7.0.1 environment", "vectors": vectors},
                          ensure_ascii=False, indent=1), encoding="utf-8")
print("wrote", out)
