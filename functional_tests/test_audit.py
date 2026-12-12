#!/usr/bin/env python3
"""Tests tools/audit.py's sprawl class on hand-written layout dumps."""

import sys
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "tools"))

import audit  # noqa: E402

FOUR = [(128, 128, 640, 384), (1024, 128, 640, 384), (128, 768, 640, 384),
        (1024, 768, 640, 384)]  # four leaf boxes, 983,040 units of content
EMPTY = (0, 0, 0, 0)


def dump(chart, leaves, composites=(), labels=()):
    """A layout dump of live leaf states, composite states as (box, top band), and label
    boxes."""
    boxes = list(leaves) + [box for box, _ in composites]
    bands = [EMPTY] * len(leaves) + [band for _, band in composites]
    states = ([{"live": 1, "submachines": [], "parent": 0} for _ in leaves] +
              [{"live": 1, "submachines": [1], "parent": 0} for _ in composites])
    return {
        "states": states,
        "submachines": [{"owner": None}, {"owner": len(leaves)}],
        "transitions": [],
        "geometry": {
            "chart": list(chart),
            "profile": {"border_band": 128},
            "state": [list(b) for b in boxes],
            "state_before": [list(b) for b in bands],
            "state_after": [list(EMPTY)] * len(boxes),
            "state_lead": [list(EMPTY)] * len(boxes),
            "state_trail": [list(EMPTY)] * len(boxes),
            "placed": [list(r) for r in labels],
            "placed_subject": [],
            "route": [],
        },
    }


def flagged(doc):
    found, _, _ = audit.audit("<svg/>", audit.boxes_of(doc), tuple(doc["geometry"]["chart"]),
                              doc, False)
    return found.get("sprawl", 0)


class TestSprawl(unittest.TestCase):
    def test_a_compact_drawing_passes(self) -> None:
        doc = dump((0, 0, 1792, 1280), FOUR)
        aspect, density = audit.sprawl(doc)
        self.assertAlmostEqual(1792 / 1280, aspect)
        self.assertAlmostEqual(983040 / (1792 * 1280), density)
        self.assertEqual(0, flagged(doc))

    def test_a_sparse_elongated_drawing_is_flagged(self) -> None:
        doc = dump((0, 0, 12000, 2000), FOUR)
        aspect, density = audit.sprawl(doc)
        self.assertAlmostEqual(6.0, aspect)
        self.assertAlmostEqual(983040 / (12000 * 2000), density)
        self.assertEqual(1, flagged(doc))

    def test_a_middling_density_is_flagged_when_elongated(self) -> None:
        doc = dump((0, 0, 6000, 2000), [(0, 0, 1320, 1000)])
        self.assertEqual((3.0, 0.11), audit.sprawl(doc))
        self.assertEqual(1, flagged(doc))

    def test_a_middling_density_passes_when_not_elongated(self) -> None:
        doc = dump((0, 0, 2400, 2000), [(0, 0, 528, 1000)])
        self.assertEqual((1.2, 0.11), audit.sprawl(doc))
        self.assertEqual(0, flagged(doc))

    def test_a_dense_row_passes_whatever_its_aspect(self) -> None:
        row = [(128 + (768 * i), 128, 640, 384) for i in range(10)]
        doc = dump((0, 0, 7808, 640), row)
        aspect, density = audit.sprawl(doc)
        self.assertAlmostEqual(7808 / 640, aspect)
        self.assertAlmostEqual(2457600 / (7808 * 640), density)
        self.assertEqual(0, flagged(doc))

    def test_a_sparse_square_drawing_is_flagged(self) -> None:
        doc = dump((0, 0, 8000, 8000), FOUR)
        self.assertAlmostEqual(983040 / 64e6, audit.sprawl(doc)[1])
        self.assertEqual(1, flagged(doc))

    def test_labels_and_composite_bands_are_content_and_a_frame_interior_is_not(self) -> None:
        frame = ((0, 0, 1792, 1280), (0, 0, 1792, 269))
        label = (900, 600, 400, 269)
        doc = dump((0, 0, 1792, 1280), FOUR, composites=[frame], labels=[label])
        self.assertAlmostEqual((983040 + (1792 * 269) + (400 * 269)) / (1792 * 1280),
                               audit.sprawl(doc)[1])


if __name__ == "__main__":
    unittest.main()
