# Copyright (c) YugabyteDB, Inc.

"""Run from managed/node-agent: python3 -m unittest thirdparty_bundle_test"""

import os
import tempfile
import unittest

from thirdparty_bundle import select_files

MANIFEST = """
schema_version: 1
binaries:
  otelcol:
    version: 0.165.1-1-fips
    packages:
      linux-amd64: otelcol-unified_0.165.1-1-fips_linux_amd64.tar.gz
      linux-arm64: otelcol-unified_0.165.1-1-fips_linux_arm64.tar.gz
"""

OTEL_AMD64 = "otelcol-unified_0.165.1-1-fips_linux_amd64.tar.gz"
OTEL_ARM64 = "otelcol-unified_0.165.1-1-fips_linux_arm64.tar.gz"


class SelectFilesTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.dir = os.path.join(self.tmp.name, "third-party")
        os.mkdir(self.dir)
        self.manifest = os.path.join(self.tmp.name, "manifest.yml")
        self.write_manifest(MANIFEST)

    def tearDown(self):
        self.tmp.cleanup()

    def write_manifest(self, text):
        with open(self.manifest, "w") as f:
            f.write(text)

    def touch(self, *names):
        for name in names:
            open(os.path.join(self.dir, name), "w").close()

    def test_bundles_listed_and_unmanaged_files(self):
        self.touch(OTEL_AMD64, OTEL_ARM64,
                   "otelcol-unified_0.145.0-1_linux_amd64.tar.gz",
                   "s3cmd-2.3.0.tar.gz", "azcopy_linux_amd64_10.34.2.tar.gz",
                   "earlyoom-linux-amd64.tar.gz", "earlyoom-linux-arm64.tar.gz",
                   "clockbound-linux-x86_64.tar.gz",
                   "prometheus-3.16.0.linux-amd64.tar.gz", "alertmanager-0.5.1.linux-amd64.tar.gz")
        os.mkdir(os.path.join(self.dir, "subdir"))
        with self.assertLogs(level="INFO") as logs:
            self.assertEqual(select_files(self.dir, self.manifest, "linux-amd64"), [
                "azcopy_linux_amd64_10.34.2.tar.gz",
                "clockbound-linux-x86_64.tar.gz",
                "earlyoom-linux-amd64.tar.gz",
                OTEL_AMD64,
                "s3cmd-2.3.0.tar.gz",
            ])
        self.assertIn("INFO:root:Skipping {}: the manifest does not list it for linux-amd64"
                      .format(OTEL_ARM64), logs.output)
        self.assertEqual(select_files(self.dir, self.manifest, "linux-arm64"), [
            "earlyoom-linux-arm64.tar.gz",
            OTEL_ARM64,
            "s3cmd-2.3.0.tar.gz",
        ])

    def test_missing_listed_package_fails(self):
        self.touch(OTEL_AMD64, "otelcol-unified_0.145.0-1_linux_arm64.tar.gz")
        with self.assertRaisesRegex(ValueError, OTEL_ARM64):
            select_files(self.dir, self.manifest, "linux-arm64")

    def test_bad_package_name_fails(self):
        for bad in ("0.165.1-1-fips_linux_amd64.tar.gz",
                    "otelcol-unified0.165.1-1-fips_linux_amd64.tar.gz",
                    "otelcol-unified_linux_amd64.tar.gz"):
            with self.subTest(bad=bad):
                self.write_manifest(MANIFEST.replace(OTEL_AMD64, bad))
                with self.assertRaisesRegex(ValueError, "name prefix"):
                    select_files(self.dir, self.manifest, "linux-amd64")


if __name__ == "__main__":
    unittest.main()
