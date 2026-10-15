"""Compare local .r files and manifests with the verified resource snapshot."""
import argparse
import csv
import hashlib
import json
from pathlib import Path


def sha256(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def main():
    here = Path(__file__).resolve().parent
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--data-dir", type=Path, default=Path(r"A:\AzurPromilia\AzurPromilia_Game\AzurPromilia_Data"))
    parser.add_argument("--output", type=Path, default=here / "comparison.json")
    args = parser.parse_args()
    ledger = here / "coverage.tsv"
    summary = json.loads((here / "summary.json").read_text(encoding="utf-8"))
    if sha256(ledger) != summary["local_evidence_sha256"][ledger.name]:
        parser.error("coverage.tsv fingerprint differs from the published snapshot")
    roots = [args.data_dir / ".res", args.data_dir / "StreamingAssets" / ".res"]
    if not all(root.is_dir() for root in roots):
        parser.error("both installed resource directories must be present")
    with ledger.open(encoding="utf-8-sig", newline="") as stream:
        baseline = {row["path"]: row for row in csv.DictReader(stream, delimiter="\t")}
    actual = {path.relative_to(args.data_dir).as_posix(): path for root in roots for path in root.rglob("*.r")}
    expected_manifests = {row["path"]: row["sha256"] for row in summary["manifest_files"]}
    current_manifests = {path.relative_to(args.data_dir).as_posix(): sha256(path)
                         for root in roots for path in root.glob("*/**/00_*.bytes")}
    changed = []
    unstable = []
    for name in sorted(baseline.keys() & actual.keys()):
        path = actual[name]
        initial = path.stat()
        same = initial.st_size == int(baseline[name]["stored_bytes"]) and sha256(path) == baseline[name]["sha256"]
        final = path.stat()
        if (initial.st_size, initial.st_mtime_ns) != (final.st_size, final.st_mtime_ns):
            unstable.append(name)
        elif not same:
            changed.append(name)
    result = {
        "identical_files": len(baseline.keys() & actual.keys()) - len(changed) - len(unstable),
        "new_files": sorted(actual.keys() - baseline.keys()),
        "missing_files": sorted(baseline.keys() - actual.keys()),
        "changed_files": changed,
        "changed_while_reading": unstable,
        "manifest_changes": sorted(name for name in expected_manifests.keys() | current_manifests.keys()
                                   if expected_manifests.get(name) != current_manifests.get(name)),
    }
    args.output.write_text(json.dumps(result, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    for field, value in result.items():
        print(f"{field} = {len(value) if isinstance(value, list) else value}")


if __name__ == "__main__":
    main()
