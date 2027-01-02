#!/bin/python3
#
# Copyright 2026 YugabyteDB, Inc. and Contributors
#
# Licensed under the Polyform Free Trial License 1.0.0 (the "License"); you
# may not use this file except in compliance with the License. You
# may obtain a copy of the License at
#
# https://github.com/YugaByte/yugabyte-db/blob/master/licenses/POLYFORM-FREE-TRIAL-LICENSE-1.0.0.txt

from unittest import TestCase

from oci.core.models import Shape, ShapeOcpuOptions

from ybops.cloud.oci.utils import OciCloudAdmin


class TestGetInstanceTypes(TestCase):
    def get_size(self, name, ocpus, memory_in_gbs, min_ocpus=None):
        shape = Shape(shape=name, ocpus=ocpus, memory_in_gbs=memory_in_gbs)
        if min_ocpus is not None:
            shape.ocpu_options = ShapeOcpuOptions(min=min_ocpus)
        admin = OciCloudAdmin()
        admin.get_shapes = lambda: [shape]
        info = admin.get_instance_types()[name]
        return info["numCores"], info["memSizeGb"]

    def test_flex_default_below_one_ocpu_is_raised(self):
        for min_ocpus in (None, 0.5, 1.0):
            with self.subTest(min_ocpus=min_ocpus):
                self.assertEqual(
                    (1.0, 12.0), self.get_size("VM.Standard.A2.Flex", 0.5, 6.0, min_ocpus))

    def test_flex_default_below_shape_minimum_is_raised(self):
        self.assertEqual((2.0, 32.0), self.get_size("VM.Standard.E5.Flex", 1.0, 16.0, 2.0))

    def test_valid_flex_default_is_unchanged(self):
        self.assertEqual((1.0, 6.0), self.get_size("VM.Standard.A1.Flex", 1.0, 6.0, 1.0))

    def test_fixed_shape_is_unchanged(self):
        self.assertEqual((0.5, 1.0), self.get_size("VM.Fixed", 0.5, 1.0))
