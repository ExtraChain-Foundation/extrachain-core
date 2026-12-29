import unittest

from committee_audit import audit, registry


def history(count=26):
    groups = []
    for epoch in range(1, count + 2):
        records = [[1, b'network', epoch, str(i).encode()] + [None] * 9 + [1, b'vrf']
                   for i in range(12) if epoch <= 24 or i != epoch % 12]
        groups.append([1, b'network', epoch, records, b'seed', 7500, 5049, 26, 10000])
    return [[1, current, scheduled, None, None] for current, scheduled in zip(groups, groups[1:])]


class CommitteeAudit(unittest.TestCase):
    def setUp(self):
        self.owners = {str(i): str(i) for i in range(12)}

    def test_rotation(self):
        report = audit(history(), self.owners, migration=True)
        self.assertTrue(report['within_operator_limit'])
        self.assertEqual(report['active_seat_epochs']['1'], 25)
        self.assertEqual(report['longest_active_streak']['1'], 24)
        self.assertEqual(report['active_seat_epochs']['3'], 26)
        self.assertTrue(report['committees'][-1]['scheduled'])

    def test_concentration_and_missing_owners(self):
        self.owners.update({'1': '0', '2': '0'})
        del self.owners['3']
        report = audit(history(), self.owners)
        self.assertFalse(report['within_operator_limit'])
        self.assertEqual(report['unmapped'], ['3'])
        self.assertEqual(report['above_two'][0], dict(operator='0', epoch=1, seats=3))
        self.assertEqual(report['above_two'][-1]['epoch'], 27)

    def test_incomplete_or_inconsistent(self):
        with self.assertRaises(ValueError):
            audit(history(25), self.owners, migration=True)
        data = history()
        data[1][1] = [*data[1][1][:4], b'other', *data[1][1][5:]]
        with self.assertRaises(ValueError):
            audit(data, self.owners)
        data = history()
        data[25][1][3] = [[*r[:2], 26, *r[3:]] for r in data[24][1][3]]
        with self.assertRaises(ValueError):
            audit(data, self.owners, migration=True)

    def test_duplicate_identity(self):
        with self.assertRaises(ValueError):
            registry([('a', 'one'), ('a', 'two')])
        data = history()
        data[0][1][3][0][3] = b'1'
        with self.assertRaises(ValueError):
            audit(data, self.owners)


if __name__ == '__main__':
    unittest.main()
