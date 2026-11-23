"""Small geometric regressions; run with ordinary Python, no Unreal required."""
import unittest
from NCSimpleAttachmentGeometry import anchor, area, check_exposure, definitions, plane_faces, specs, union


class ContactGeometryTests(unittest.TestCase):
    def test_overlapping_supports_are_not_counted_twice(self):
        a = [(0, 0), (2, 0), (2, 2), (0, 2)]
        b = [(1, 1), (3, 1), (3, 3), (1, 3)]
        self.assertAlmostEqual(sum(map(area, union([a, b]))), 7)
        self.assertAlmostEqual(sum(map(area, union([a, a]))), 4)

    def test_reject_arm_top_buried_in_upright(self):
        row = next(r for r in specs() if r['name'] == 'AC_Bracket_W88')
        prop = definitions()['PROPS']['AC_Bracket_W88'][0]()
        row['anchors'][1] = anchor('BodySocket', 'Socket', 'Test', (0, 0, 1), (0, 1, 0),
                                   plane_faces(prop, (0, 0, 1), 0), (0, 0, 0))
        with self.assertRaisesRegex(AssertionError, 'contact hidden'):
            check_exposure(row)

    def test_all_authored_contacts_escape_their_own_prop(self):
        rows = specs()
        self.assertEqual(len(rows), 37)
        for row in rows:
            with self.subTest(prop=row['name']):
                check_exposure(row)


if __name__ == '__main__':
    unittest.main()
