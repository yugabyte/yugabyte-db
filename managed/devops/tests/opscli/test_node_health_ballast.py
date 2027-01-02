# Copyright (c) YugabyteDB, Inc.

import os
import shutil
import sys
import tempfile
import types
import unittest

TEMPLATE = os.path.join(os.path.dirname(os.path.abspath(__file__)),
                        "../../../src/main/resources/health/node_health.py.template")


def load_node_health():
    """The script as YBA uploads it, except that its placeholders are left unfilled."""
    module = types.ModuleType("node_health")
    sys.modules[module.__name__] = module
    with open(TEMPLATE) as f:
        exec(compile(f.read(), TEMPLATE, "exec"), module.__dict__)
    return module


node_health = load_node_health()


class BallastCheckTest(unittest.TestCase):

    def setUp(self):
        self.mount_point = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, self.mount_point)
        self.ballast = os.path.join(self.mount_point, node_health.BALLAST_FILE_NAME)

    def check(self, mount_points):
        # The check needs nothing that the constructor would set up beyond the node's identity.
        checker = object.__new__(node_health.NodeChecker)
        checker.node, checker.node_name, checker.node_identifier = "10.0.0.1", "n1", ""
        return checker.check_ballast(mount_points).as_json()

    def values(self, entry):
        metric, = entry["metrics"]
        self.assertEqual("yb_node_ballast_allocated_bytes", metric["name"])
        return {value["labels"][0]["value"]: value["value"] for value in metric.get("values", [])}

    def test_missing_file(self):
        entry = self.check([self.mount_point])

        self.assertEqual({self.mount_point: 0}, self.values(entry))
        self.assertTrue(entry["metrics_only"])
        self.assertFalse(entry["has_error"])

    def test_allocated_file(self):
        with open(self.ballast, "wb") as f:
            f.write(os.urandom(1024 * 1024))
            f.flush()
            os.fsync(f.fileno())

        self.assertGreaterEqual(self.values(self.check([self.mount_point]))[self.mount_point],
                                1024 * 1024)

    def test_sparse_file(self):
        size = 1024 * 1024 * 1024
        with open(self.ballast, "wb") as f:
            f.truncate(size)

        self.assertLess(self.values(self.check([self.mount_point]))[self.mount_point], 1024 * 1024)

    def test_one_value_per_disk(self):
        other = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, other)
        with open(self.ballast, "wb") as f:
            f.write(b"x" * 4096)
            f.flush()
            os.fsync(f.fileno())

        values = self.values(self.check([self.mount_point, other]))

        self.assertGreater(values[self.mount_point], 0)
        self.assertEqual(0, values[other])

    def test_unreadable_disk_has_no_value(self):
        # A file where the mount point should be makes stat fail with something other than ENOENT.
        not_a_directory = os.path.join(self.mount_point, "file")
        open(not_a_directory, "w").close()

        self.assertEqual({}, self.values(self.check([not_a_directory])))


if __name__ == "__main__":
    unittest.main()
