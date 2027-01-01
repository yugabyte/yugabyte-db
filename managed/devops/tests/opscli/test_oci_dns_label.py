#!/bin/python3
#
# Copyright 2026 YugabyteDB, Inc. and Contributors
#
# Licensed under the Polyform Free Trial License 1.0.0 (the "License"); you
# may not use this file except in compliance with the License. You
# may obtain a copy of the License at
#
# https://github.com/YugaByte/yugabyte-db/blob/master/licenses/POLYFORM-FREE-TRIAL-LICENSE-1.0.0.txt

import re
from unittest import TestCase

from ybops.cloud.oci.utils import MAX_DNS_LABEL_LENGTH, sanitize_dns_label

VALID_LABEL = re.compile(r"^[a-z][a-z0-9-]*[a-z0-9]$")


class TestSanitizeDnsLabel(TestCase):
    def test_short_name_is_kept(self):
        self.assertEqual(sanitize_dns_label("yb-dev-Univ_1-n1"), "yb-dev-univ-1-n1")

    def test_name_of_max_length_is_kept(self):
        name = "yb-" + "a" * (MAX_DNS_LABEL_LENGTH - 3)
        self.assertEqual(sanitize_dns_label(name), name)

    def test_long_names_differing_only_at_end_stay_unique(self):
        prefix = "yb-abcd-" + "u" * 45 + "-readonly1-n"
        labels = [sanitize_dns_label(prefix + str(i)) for i in range(1, 4)]
        self.assertEqual(len(set(labels)), 3)
        for label in labels:
            self.assertLessEqual(len(label), MAX_DNS_LABEL_LENGTH)
            self.assertRegex(label, VALID_LABEL)
            self.assertTrue(label.startswith("yb-abcd-uuuu"))

    def test_long_name_label_format(self):
        # Pinned so a relaunch of the same node always gets the same hostname.
        name = "yb-abcd-" + "u" * 60 + "-n1"
        self.assertEqual(sanitize_dns_label(name), "yb-abcd-" + "u" * 46 + "-6b5f8785")

    def test_cut_before_hyphen_has_no_double_hyphen(self):
        name = "yb-" + "a" * 50 + "-" + "b" * 20
        label = sanitize_dns_label(name)
        self.assertNotIn("--", label)
        self.assertRegex(label, VALID_LABEL)

    def test_empty_names(self):
        self.assertIsNone(sanitize_dns_label(""))
        self.assertIsNone(sanitize_dns_label("---"))
