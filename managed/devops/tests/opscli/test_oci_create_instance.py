#!/bin/python3
#
# Copyright 2026 YugabyteDB, Inc. and Contributors
#
# Licensed under the Polyform Free Trial License 1.0.0 (the "License"); you
# may not use this file except in compliance with the License. You
# may obtain a copy of the License at
#
# https://github.com/YugaByte/yugabyte-db/blob/master/licenses/POLYFORM-FREE-TRIAL-LICENSE-1.0.0.txt

from types import SimpleNamespace
from unittest import TestCase
from unittest.mock import MagicMock

import oci
from oci.core import ComputeClient
from oci.core.models import LaunchOptions

from ybops.cloud.oci.cloud import OciCloud
from ybops.cloud.oci.utils import OciCloudAdmin
from ybops.common.exceptions import YBOpsRuntimeError

IMAGE_ID = "ocid1.image.oc1..marketplace"


class TestCreateInstanceLaunchErrors(TestCase):
    def setUp(self):
        self.compute = MagicMock()
        self.admin = OciCloudAdmin()
        self.admin._config = {}
        self.admin._compartment_id = "ocid1.compartment.oc1..yb"
        self.admin._build_client = (
            lambda client_class: self.compute if client_class is ComputeClient else MagicMock())
        self.admin.resolve_availability_domain = lambda ad, compartment_id=None: ad

    def create(self):
        self.admin.create_instance(
            "us-sanjose-1", "AD-1", "ocid1.subnet.oc1..yb", "yb-n1", "VM.Standard.E4.Flex",
            "cluster-server", IMAGE_ID, 0, 100)

    def test_not_found_names_image_and_subscription(self):
        self.compute.launch_instance.side_effect = oci.exceptions.ServiceError(
            404, "NotAuthorizedOrNotFound", {},
            "Authorization failed or requested resource not found.")

        with self.assertRaises(YBOpsRuntimeError) as ctx:
            self.create()
        message = str(ctx.exception)
        self.assertIn(IMAGE_ID, message)
        self.assertIn("Authorization failed or requested resource not found.", message)
        self.assertIn("subscribe the compartment to that image version", message)

    def test_other_launch_errors_are_unchanged(self):
        error = oci.exceptions.ServiceError(400, "LimitExceeded", {}, "Out of host capacity.")
        self.compute.launch_instance.side_effect = error

        with self.assertRaises(oci.exceptions.ServiceError) as ctx:
            self.create()
        self.assertIs(error, ctx.exception)


class TestCreateInstanceDevicePaths(TestCase):
    """YNP finds the disk for each name device_names returns by the LUN its device path gives it."""

    def setUp(self):
        self.compute = MagicMock()
        self.compute.get_volume_attachment.return_value.data = SimpleNamespace(
            lifecycle_state="ATTACHED")
        self.admin = OciCloudAdmin()
        self.admin._config = {}
        self.admin._compartment_id = "ocid1.compartment.oc1..yb"
        self.admin._build_client = (
            lambda client_class: self.compute if client_class is ComputeClient else MagicMock())
        self.admin.resolve_availability_domain = lambda ad, compartment_id=None: ad
        self.admin._wait_for_instance_network = MagicMock()
        self.admin.create_volume = lambda display_name, **kwargs: SimpleNamespace(
            id="ocid1.volume.oc1.." + display_name)

    def attached(self, launch_options, shape="VM.Standard.E4.Flex", ocpus=None, memory=None):
        self.compute.get_instance.return_value.data = SimpleNamespace(
            id="ocid1.instance.oc1..yb-n1", lifecycle_state="RUNNING",
            launch_options=launch_options)
        self.admin.create_instance(
            "us-sanjose-1", "AD-1", "ocid1.subnet.oc1..yb", "yb-n1", shape,
            "cluster-server", IMAGE_ID, 2, 100, ocpus=ocpus, memory_in_gbs=memory)
        details = [c.args[0] for c in self.compute.attach_volume.call_args_list]
        return [(d.volume_id.rsplit("..", 1)[1], d.device) for d in details]

    def test_device_paths_match_device_names(self):
        attached = self.attached(LaunchOptions(is_consistent_volume_naming_enabled=True))

        self.assertEqual([("yb-n1-vol-0", "/dev/oracleoci/oraclevdb"),
                          ("yb-n1-vol-1", "/dev/oracleoci/oraclevdc")], attached)
        names = OciCloud().get_device_names(
            SimpleNamespace(num_volumes=2, instance_type="VM.Standard.E4.Flex"))
        self.assertEqual(["/dev/oracleoci/oraclev" + name[1:] for name in names],
                         [device for _, device in attached])

    def test_no_device_path_when_image_turns_them_off(self):
        no_paths = [("yb-n1-vol-0", None), ("yb-n1-vol-1", None)]
        for launch_options in (
                LaunchOptions(is_consistent_volume_naming_enabled=False), LaunchOptions(), None):
            with self.subTest(launch_options=launch_options):
                self.compute.attach_volume.reset_mock()
                self.assertEqual(no_paths, self.attached(launch_options))

    def test_local_nvme_shape_attaches_nothing(self):
        attached = self.attached(
            LaunchOptions(is_consistent_volume_naming_enabled=True),
            shape="VM.DenseIO.E4.Flex", ocpus=8, memory=128)

        self.assertEqual([], attached)
