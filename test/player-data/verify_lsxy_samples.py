"""Replay two public OCR fixtures through lsxy-gacha-export-tool's desktop data path."""
import argparse
import sys
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("checkout", type=Path, help="lsxy-gacha-export-tool checkout at 13f2a4c")
    args = parser.parse_args()
    root = args.checkout.resolve()
    sys.path.insert(0, str(root / "src"))

    from lsxy_capture import __version__
    from lsxy_capture.ocr import load_boxes
    from lsxy_capture.service import parse_boxes
    from lsxy_capture.ui.state import CaptureState

    assert __version__ == "0.9.1", __version__
    state = CaptureState()
    state.set_profile(uid="00001")  # Synthetic local identifier.
    sizes = []
    box_counts = []
    for page in (2, 3, 2):
        sample = root / "tests" / "fixtures" / f"history_xd_p{page}.json"
        boxes = load_boxes(sample)
        partial = parse_boxes("gacha", boxes)
        assert len(partial["records"]) == 5
        state.add_parsed(str(sample), "gacha", partial, boxes=boxes)
        sizes.append(len(state.capture.records))
        box_counts.append(len(boxes))

    result = state.payload()
    assert not result["errors"], result["errors"]
    payload = result["payload"]
    records = payload["gachaRecords"]
    assert box_counts == [36, 36, 36] and sizes == [5, 10, 10]
    assert payload["schemaVersion"] == "lsxy-player/v1" and payload["kind"] == "playerProfile"
    assert len(records) == len({row["id"] for row in records}) == 10
    assert len({row["batchId"] for row in records}) == 1
    assert [row["batchIndex"] for row in records] == list(range(10))
    assert {row["batchSize"] for row in records} == {10}
    assert {row.gacha_time for row in state.capture.records} == {"2026-11-26T12:53+08:00"}
    assert all(row.record_id is None for row in state.capture.records)
    print("Pages 2, 3, 2 ->", sizes, "records retained.")
    print("lsxy-player/v1: 10 generated IDs, one inferred batch, zero source record IDs.")


if __name__ == "__main__":
    main()
