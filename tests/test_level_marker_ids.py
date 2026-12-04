#!/usr/bin/env python3
"""Durable Biscuit marker names must not depend on authoring list order."""
import copy
import json
import pathlib
import sys
import tempfile
import unittest

sys.dont_write_bytecode = True
ROOT = pathlib.Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import level_to_c as tool


class MarkerIds(unittest.TestCase):
    def setUp(self):
        self.doc = json.loads((ROOT / "assets/level/biscuit.json").read_text())

    def test_identity_survives_insert_and_reorder(self):
        original = tool.convert(self.doc)[3]
        changed = copy.deepcopy(self.doc)
        changed["markers"].reverse()
        changed["markers"].insert(0, {"id": "C_cookie_new", "kind": "fuel", "x": 99, "y": 9})
        new = tool.convert(changed)[3]
        self.assertEqual({m[4]: m[:4] for m in original},
                         {m[4]: m[:4] for m in new if m[4] != "C_cookie_new"})
        with tempfile.TemporaryDirectory() as folder:
            p = pathlib.Path(folder)
            tool.write_h(p / "level_gen.h")
            tool.write_c(p / "level_gen.c", *tool.convert(self.doc)[:4])
            tool.write_ids(p / "scene_ids.h", original)
            self.assertEqual((p / "level_gen.h").read_bytes(), (ROOT / "examples/biscuit/level_gen.h").read_bytes())
            self.assertEqual((p / "level_gen.c").read_bytes(), (ROOT / "examples/biscuit/level_gen.c").read_bytes())
            self.assertEqual((p / "scene_ids.h").read_bytes(), (ROOT / "examples/biscuit/scene_ids.h").read_bytes())
            # All three output forms retain each ID's association, not merely
            # the same set of names after a positional reorder.
            mesh, segs, boxes, ordered, ranges = tool.convert(changed)
            tool.write_c(p / "reordered.c", mesh, segs, boxes, ordered)
            tool.write_ids(p / "reordered.h", ordered)
            tool.write_obj(p / "reordered.obj", mesh, segs, boxes, ordered,
                           meta="test", ranges=ranges)
            c = (p / "reordered.c").read_text()
            ids = (p / "reordered.h").read_text()
            obj = (p / "reordered.obj").read_text()
            for i, m in enumerate(ordered):
                self.assertIn('    { %d, %s, %s, %s, "%s" },' %
                              (m[0], tool.cf(m[1]), tool.cf(m[2]), tool.cf(m[3]), m[4]), c)
                self.assertIn('    { "%s", %d, %d, %s, %s, %s },' %
                              (m[4], m[0], i, tool.cf(m[1]), tool.cf(m[2]), tool.cf(m[3])), ids)
                self.assertIn(f"# marker {m[4]} kind={m[0]} x={m[1]} y={m[2]} a={m[3]}", obj)


    def test_missing_duplicate_wrong_kind_and_unsafe_ids_rejected(self):
        for bad in [None, "", "S_spawn_09", "C_cookie_quote\"", "C_cookie_" + "x" * 70]:
            doc = copy.deepcopy(self.doc)
            if bad is None:
                del doc["markers"][0]["id"]
            else:
                doc["markers"][0]["id"] = bad
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                tool.convert(doc)
        doc = copy.deepcopy(self.doc)
        doc["markers"][1]["id"] = doc["markers"][0]["id"]
        with self.assertRaises(ValueError):
            tool.convert(doc)


if __name__ == "__main__":
    unittest.main()
