# SPDX-License-Identifier: GPL-2.0-or-later
"""The machine as a whole"""
import unittest
from cmc import *


class Snapshots(Test):
    def test_refused(self):
        """No snapshot is better than one without the state of the devices"""
        m = self.machine()
        self.assertIn("harman-cmc", m.hmp("savevm x"))
        answer = m.qmp("migrate", uri="file:" + m.path("state"))
        self.assertIn("harman-cmc", answer.get("desc", "migration started"))


if __name__ == "__main__":
    unittest.main()
