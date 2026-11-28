"""Check that every npm package version equals project(VERSION) in CMakeLists.txt.

Usage: version.py [TAG]   (TAG such as v0.1.0 must match as well; used by the release workflow)
"""

import json
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
NODE = ROOT / "bindings" / "node"


def main():
    match = re.search(r"project\([^)]*?VERSION\s+(\S+)", (ROOT / "CMakeLists.txt").read_text())
    if not match:
        sys.exit("project(VERSION) not found in CMakeLists.txt")
    expected = match.group(1)
    found = {"CMakeLists.txt": expected}
    if len(sys.argv) > 1:
        found["tag"] = sys.argv[1].removeprefix("v")
    for path in [NODE / "package.json", *sorted(NODE.glob("npm/*/package.json"))]:
        package = json.loads(path.read_text())
        found[str(path.relative_to(ROOT))] = package["version"]
        for name, version in package.get("optionalDependencies", {}).items():
            found[f"{path.relative_to(ROOT)} optionalDependencies.{name}"] = version
    bad = {name: version for name, version in found.items() if version != expected}
    for name, version in bad.items():
        print(f"{name}: {version} != {expected}", file=sys.stderr)
    return 1 if bad else 0


sys.exit(main())
