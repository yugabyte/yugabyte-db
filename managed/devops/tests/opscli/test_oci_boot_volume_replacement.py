#!/bin/python3
#
# Copyright 2026 YugabyteDB, Inc. and Contributors
#
# Licensed under the Polyform Free Trial License 1.0.0 (the "License"); you
# may not use this file except in compliance with the License. You
# may obtain a copy of the License at
#
# https://github.com/YugaByte/yugabyte-db/blob/master/licenses/POLYFORM-FREE-TRIAL-LICENSE-1.0.0.txt

import json
from types import SimpleNamespace
from unittest import TestCase
from unittest.mock import MagicMock, call, patch

import oci

from ybops.cloud.oci.cloud import OciCloud
from ybops.cloud.oci.method import OciReplaceRootVolumeMethod
from ybops.cloud.oci.utils import OciCloudAdmin
from ybops.common.exceptions import YBOpsRuntimeError

INSTANCE_ID = "ocid1.instance.oc1..node"
IMAGE_ID = "ocid1.image.oc1..target"
RESERVATION_ID = "ocid1.capacityreservation.oc1..res1"
NODE_TAGS = {"universe-uuid": "universe-1", "node-uuid": "node-1"}


def new_admin():
    admin = object.__new__(OciCloudAdmin)
    admin._compute_client = MagicMock()
    admin._blockstorage_client = MagicMock()
    admin._compartment_id = "ocid1.compartment.oc1..yb"
    admin._list_all = lambda list_func, *args, **kwargs: list_func(*args, **kwargs)
    return admin


class TestReplaceBootVolume(TestCase):
    def setUp(self):
        self.admin = new_admin()
        self.compute = self.admin._compute_client
        self.blockstorage = self.admin._blockstorage_client
        self.compute.get_instance.return_value.data = SimpleNamespace(
            id=INSTANCE_ID,
            availability_domain="AD-1",
            compartment_id="ocid1.compartment.oc1..yb",
            freeform_tags=dict(NODE_TAGS, Name="yb-n1"))
        self.compute.list_boot_volume_attachments.return_value = [
            SimpleNamespace(lifecycle_state="DETACHED", boot_volume_id="older"),
            SimpleNamespace(lifecycle_state="ATTACHED", boot_volume_id="current"),
        ]
        self.blockstorage.get_boot_volume.return_value.data = SimpleNamespace(
            id="current", freeform_tags={"team": "db"}, size_in_gbs=100,
            kms_key_id="ocid1.key.oc1..cmk", image_id="ocid1.image.oc1..current",
            vpus_per_gb=10, time_created=3, is_hydrated=True)

        def update_boot_volume(volume_id, details):
            if details.vpus_per_gb is not None:
                volume = self.blockstorage.get_boot_volume(volume_id).data
                if not volume.is_hydrated:
                    raise oci.exceptions.ServiceError(
                        409, "Conflict", {}, "vpus may not be updated while hydrating")
                volume.vpus_per_gb = details.vpus_per_gb

        self.blockstorage.update_boot_volume.side_effect = update_boot_volume

        def update_instance(*_):
            # The old volume must be tagged before OCI detaches it.
            self.assertTrue(self.blockstorage.update_boot_volume.called)
            return SimpleNamespace(headers={"opc-work-request-id": "work-request-1"})

        self.compute.update_instance.side_effect = update_instance
        self.work_requests = MagicMock()
        self.work_requests.list_work_requests.return_value = []
        self.work_requests.get_work_request.return_value.data = SimpleNamespace(
            status="SUCCEEDED")
        self.admin._build_client = MagicMock(return_value=self.work_requests)

    def test_replaces_from_image_keeping_size_and_key(self):
        self.admin.replace_boot_volume(INSTANCE_ID, IMAGE_ID)

        (volume_id, tag_details), _ = self.blockstorage.update_boot_volume.call_args
        self.assertEqual("current", volume_id)
        self.assertEqual(dict(NODE_TAGS, team="db"), tag_details.freeform_tags)
        (instance_id, details), _ = self.compute.update_instance.call_args
        self.assertEqual(INSTANCE_ID, instance_id)
        self.assertEqual(IMAGE_ID, details.source_details.image_id)
        self.assertEqual(100, details.source_details.boot_volume_size_in_gbs)
        self.assertEqual("ocid1.key.oc1..cmk", details.source_details.kms_key_id)
        self.assertTrue(details.source_details.is_preserve_boot_volume_enabled)
        self.work_requests.get_work_request.assert_called_once_with("work-request-1")
        # The new volume has the old one's VPUs, so only the tags were updated.
        self.blockstorage.update_boot_volume.assert_called_once()

    def replaced_by(self, replacement):
        """The current volume is at 20 VPUs/GB, and replacement is attached in its place."""
        current = self.blockstorage.get_boot_volume.return_value.data
        current.vpus_per_gb = 20
        volumes = {"current": current, replacement.id: replacement}
        self.blockstorage.get_boot_volume.side_effect = (
            lambda volume_id: SimpleNamespace(data=volumes[volume_id]))
        attached = ["current"]

        def update_instance(*_):
            attached[0] = replacement.id
            return SimpleNamespace(headers={"opc-work-request-id": "work-request-1"})

        self.compute.update_instance.side_effect = update_instance
        self.compute.list_boot_volume_attachments.side_effect = lambda *_, **__: [
            SimpleNamespace(lifecycle_state="ATTACHED", boot_volume_id=attached[0])]

    def test_restores_vpus_of_old_volume_on_new_volume(self):
        self.replaced_by(SimpleNamespace(
            id="replacement", vpus_per_gb=10, lifecycle_state="AVAILABLE", is_hydrated=True))

        self.admin.replace_boot_volume(INSTANCE_ID, IMAGE_ID)

        (volume_id, details), _ = self.blockstorage.update_boot_volume.call_args
        self.assertEqual("replacement", volume_id)
        self.assertEqual(20, details.vpus_per_gb)

    @patch("ybops.cloud.oci.utils.time.sleep")
    def test_restores_vpus_once_new_volume_is_hydrated(self, sleep):
        replacement = SimpleNamespace(
            id="replacement", vpus_per_gb=10, lifecycle_state="AVAILABLE", is_hydrated=False)
        self.replaced_by(replacement)
        sleep.side_effect = lambda _: setattr(replacement, "is_hydrated", True)

        self.admin.replace_boot_volume(INSTANCE_ID, IMAGE_ID)

        self.assertEqual(20, replacement.vpus_per_gb)
        sleep.assert_called_once_with(10)

    @patch("ybops.cloud.oci.utils.time.sleep")
    @patch("ybops.cloud.oci.utils.time.time", side_effect=[0, 1800])
    def test_hydration_that_never_finishes_times_out(self, _, sleep):
        boot_volume = self.blockstorage.get_boot_volume.return_value.data
        boot_volume.is_hydrated = False

        with self.assertRaises(YBOpsRuntimeError) as ctx:
            self.admin._set_boot_volume_vpus(boot_volume, 20)
        self.assertIn("to finish hydrating", str(ctx.exception))
        self.blockstorage.update_boot_volume.assert_not_called()

    def replaced_earlier(self, *kept_boot_volumes):
        """The attached volume is from IMAGE_ID at 10 VPUs/GB, the earlier ones were kept."""
        current = self.blockstorage.get_boot_volume.return_value.data
        current.image_id = IMAGE_ID
        current.lifecycle_state = "AVAILABLE"
        self.blockstorage.list_boot_volumes.return_value = [current] + [
            SimpleNamespace(
                id=volume_id, image_id=image_id, vpus_per_gb=vpus_per_gb,
                time_created=time_created, lifecycle_state="AVAILABLE", freeform_tags=tags)
            for volume_id, image_id, vpus_per_gb, time_created, tags in kept_boot_volumes]

    def test_retry_restores_vpus_from_kept_volume(self):
        # An earlier call replaced the volume but failed before setting its VPUs.
        self.replaced_earlier(
            ("old", "ocid1.image.oc1..current", 20, 1, NODE_TAGS),
            ("other-node", "ocid1.image.oc1..current", 30, 2,
             dict(NODE_TAGS, **{"node-uuid": "node-2"})))

        self.admin.replace_boot_volume(INSTANCE_ID, IMAGE_ID)

        self.compute.update_instance.assert_not_called()
        self.blockstorage.update_boot_volume.assert_called_once()
        (volume_id, details), _ = self.blockstorage.update_boot_volume.call_args
        self.assertEqual("current", volume_id)
        self.assertEqual(20, details.vpus_per_gb)

    def test_forced_retry_restores_vpus_of_volume_from_same_image(self):
        # A forced upgrade re-imaged a node already on IMAGE_ID and failed before setting VPUs.
        # An older volume left by an earlier upgrade must not be used instead.
        self.replaced_earlier(
            ("stale", "ocid1.image.oc1..older", 30, 1, NODE_TAGS),
            ("old", IMAGE_ID, 20, 2, NODE_TAGS))

        self.admin.replace_boot_volume(INSTANCE_ID, IMAGE_ID, force=True)

        self.compute.update_instance.assert_called_once()
        (volume_id, details), _ = self.blockstorage.update_boot_volume.call_args
        self.assertEqual("current", volume_id)
        self.assertEqual(20, details.vpus_per_gb)

    def test_retry_ignores_kept_volumes_without_node_uuid_on_instance(self):
        # Volumes tagged only with the universe can be other nodes'.
        self.compute.get_instance.return_value.data.freeform_tags = {
            "universe-uuid": "universe-1"}
        self.replaced_earlier(("other-node", "ocid1.image.oc1..current", 20, 1,
                               dict(NODE_TAGS, **{"node-uuid": "node-2"})))

        self.admin.replace_boot_volume(INSTANCE_ID, IMAGE_ID)

        self.blockstorage.update_boot_volume.assert_not_called()

    def test_retry_keeps_vpus_changed_after_replacement(self):
        self.replaced_earlier(("old", "ocid1.image.oc1..current", 20, 1, NODE_TAGS))
        self.blockstorage.get_boot_volume.return_value.data.vpus_per_gb = 30

        self.admin.replace_boot_volume(INSTANCE_ID, IMAGE_ID)

        self.blockstorage.update_boot_volume.assert_not_called()

    @patch("ybops.cloud.oci.utils.time.sleep")
    @patch("ybops.cloud.oci.utils.time.time", side_effect=[0, 300])
    def test_vpus_update_that_never_applies_times_out(self, _, sleep):
        self.blockstorage.update_boot_volume.side_effect = None
        boot_volume = self.blockstorage.get_boot_volume.return_value.data

        with self.assertRaises(YBOpsRuntimeError) as ctx:
            self.admin._set_boot_volume_vpus(boot_volume, 20)
        self.assertIn("to reach 20 VPUs/GB", str(ctx.exception))

    def test_raises_boot_volume_below_minimum_to_minimum(self):
        self.blockstorage.get_boot_volume.return_value.data.size_in_gbs = 47

        self.admin.replace_boot_volume(INSTANCE_ID, IMAGE_ID)

        (_, details), _ = self.compute.update_instance.call_args
        self.assertEqual(50, details.source_details.boot_volume_size_in_gbs)

    def test_leaves_tags_of_a_volume_that_has_the_node_tags(self):
        # A YBA node's boot volume at OCI's limit of 10 freeform tags.
        self.blockstorage.get_boot_volume.return_value.data.freeform_tags = dict(
            NODE_TAGS, **{"tag-{}".format(i): "value" for i in range(8)})
        self.compute.update_instance.side_effect = None
        self.compute.update_instance.return_value = SimpleNamespace(
            headers={"opc-work-request-id": "work-request-1"})

        self.admin.replace_boot_volume(INSTANCE_ID, IMAGE_ID)

        self.blockstorage.update_boot_volume.assert_not_called()
        self.compute.update_instance.assert_called_once()

    def test_failed_work_request_reports_its_errors(self):
        self.work_requests.get_work_request.return_value.data.status = "FAILED"
        self.work_requests.list_work_request_errors.return_value = [
            SimpleNamespace(message="Invalid image")]

        with self.assertRaises(YBOpsRuntimeError) as ctx:
            self.admin.replace_boot_volume(INSTANCE_ID, IMAGE_ID)
        self.assertIn("ended FAILED: Invalid image", str(ctx.exception))

    @patch("ybops.cloud.oci.utils.time.sleep")
    def test_polls_work_request_at_a_fixed_interval(self, sleep):
        self.work_requests.get_work_request.side_effect = [
            SimpleNamespace(data=SimpleNamespace(status=status))
            for status in ("ACCEPTED", "IN_PROGRESS", "SUCCEEDED")]

        self.admin.replace_boot_volume(INSTANCE_ID, IMAGE_ID)

        self.assertEqual([call(10), call(10)], sleep.call_args_list)

    @patch("ybops.cloud.oci.utils.time.sleep")
    @patch("ybops.cloud.oci.utils.time.time", side_effect=[0, 0, 599, 600])
    def test_stuck_work_request_times_out(self, _, sleep):
        self.work_requests.get_work_request.return_value.data.status = "IN_PROGRESS"

        with self.assertRaises(YBOpsRuntimeError) as ctx:
            self.admin._wait_for_work_request(self.work_requests, "work-request-1")
        self.assertIn("Timeout waiting for work request work-request-1", str(ctx.exception))
        self.assertEqual(2, self.work_requests.get_work_request.call_count)

    def test_leaves_boot_volume_already_from_image(self):
        self.blockstorage.get_boot_volume.return_value.data.image_id = IMAGE_ID

        self.admin.replace_boot_volume(INSTANCE_ID, IMAGE_ID)

        self.blockstorage.update_boot_volume.assert_not_called()
        self.compute.update_instance.assert_not_called()

    def test_force_replaces_boot_volume_already_from_image(self):
        self.blockstorage.get_boot_volume.return_value.data.image_id = IMAGE_ID

        self.admin.replace_boot_volume(INSTANCE_ID, IMAGE_ID, force=True)

        self.compute.update_instance.assert_called_once()

    def test_waits_for_unfinished_work_request_before_checking(self):
        def finish_earlier_replacement(work_request_id):
            self.blockstorage.get_boot_volume.return_value.data.image_id = IMAGE_ID
            return SimpleNamespace(data=SimpleNamespace(status="SUCCEEDED"))

        self.work_requests.get_work_request.side_effect = finish_earlier_replacement
        self.work_requests.list_work_requests.return_value = [
            SimpleNamespace(id="earlier", status="IN_PROGRESS", operation_type="UpdateInstance"),
            SimpleNamespace(id="launch", status="SUCCEEDED", operation_type="LaunchInstance"),
        ]

        self.admin.replace_boot_volume(INSTANCE_ID, IMAGE_ID)

        self.work_requests.list_work_requests.assert_called_once_with(
            "ocid1.compartment.oc1..yb", resource_id=INSTANCE_ID)
        self.work_requests.get_work_request.assert_called_once_with("earlier")
        self.compute.update_instance.assert_not_called()

    def test_missing_boot_volume_fails_before_update(self):
        self.compute.list_boot_volume_attachments.return_value = []

        with self.assertRaises(YBOpsRuntimeError):
            self.admin.replace_boot_volume(INSTANCE_ID, IMAGE_ID)
        self.compute.update_instance.assert_not_called()


class TestDeleteDetachedBootVolumes(TestCase):
    def setUp(self):
        self.admin = new_admin()
        self.admin.resolve_availability_domain = MagicMock(return_value="AD-1")

    def test_deletes_only_detached_volumes_of_the_node(self):
        def boot_volume(volume_id, tags, state="AVAILABLE"):
            return SimpleNamespace(
                id=volume_id, display_name=volume_id, freeform_tags=tags, lifecycle_state=state)

        self.admin._blockstorage_client.list_boot_volumes.return_value = [
            boot_volume("detached", dict(NODE_TAGS, Name="yb-n1")),
            boot_volume("attached", NODE_TAGS),
            boot_volume("other-node", dict(NODE_TAGS, **{"node-uuid": "node-2"})),
            boot_volume("untagged", None),
            boot_volume("terminating", NODE_TAGS, state="TERMINATING"),
        ]
        self.admin._compute_client.list_boot_volume_attachments.side_effect = (
            lambda availability_domain, compartment_id, boot_volume_id: [
                SimpleNamespace(
                    lifecycle_state="ATTACHED" if boot_volume_id == "attached" else "DETACHED")
            ])

        self.assertEqual(
            ["detached"], self.admin.delete_detached_boot_volumes("ad-1", NODE_TAGS))
        self.admin._blockstorage_client.delete_boot_volume.assert_called_once_with("detached")

    def test_requires_tags(self):
        with self.assertRaises(YBOpsRuntimeError):
            self.admin.delete_detached_boot_volumes("ad-1", {})
        self.admin._blockstorage_client.list_boot_volumes.assert_not_called()


class TestDeleteVolumes(TestCase):
    def setUp(self):
        self.cloud = object.__new__(OciCloud)
        self.admin = MagicMock()
        self.admin.delete_detached_boot_volumes.return_value = []
        self.admin.list_volumes_by_tags.return_value = [
            SimpleNamespace(id="detached", display_name="detached", lifecycle_state="AVAILABLE"),
            SimpleNamespace(id="creating", display_name="creating", lifecycle_state="PROVISIONING"),
        ]
        self.cloud.get_admin = MagicMock(return_value=self.admin)
        self.args = SimpleNamespace(
            instance_tags=json.dumps(NODE_TAGS), region="us-ashburn-1", zone="ad-1",
            volume_id=None, search_pattern="yb-n1")

    def test_keeps_data_volumes_while_instance_exists(self):
        self.cloud.get_host_info = MagicMock(return_value={"id": INSTANCE_ID})

        self.cloud.delete_volumes(self.args)

        self.admin.delete_detached_boot_volumes.assert_called_once_with(
            "ad-1", NODE_TAGS, volume_ids=None)
        self.admin.list_volumes_by_tags.assert_not_called()
        self.admin.delete_volume.assert_not_called()

    def test_sweeps_detached_data_volumes_once_instance_is_gone(self):
        self.cloud.get_host_info = MagicMock(return_value=None)

        self.cloud.delete_volumes(self.args)

        self.admin.delete_detached_boot_volumes.assert_called_once_with(
            "ad-1", NODE_TAGS, volume_ids=None)
        self.admin.delete_volume.assert_called_once_with("detached")


class TestUpdateDisk(TestCase):
    def setUp(self):
        self.admin = new_admin()
        self.blockstorage = self.admin._blockstorage_client
        self.admin._compute_client.list_volume_attachments.return_value = [
            SimpleNamespace(lifecycle_state="ATTACHED", volume_id="d0"),
            SimpleNamespace(lifecycle_state="DETACHED", volume_id="old"),
            SimpleNamespace(lifecycle_state="ATTACHED", volume_id="d1"),
        ]
        self.cloud = object.__new__(OciCloud)
        self.cloud.admin = self.admin
        self.cloud.get_host_info = MagicMock(return_value={"id": INSTANCE_ID})
        self.args = SimpleNamespace(
            search_pattern="yb-n1", volume_size=150, mount_points="/mnt/d0", num_volumes=1)

    @patch("ybops.cloud.oci.utils.time.sleep")
    def test_waits_for_each_attached_volume_to_have_the_new_size(self, sleep):
        # The volume can still read AVAILABLE at the old size right after the update.
        self.blockstorage.get_volume.side_effect = [
            MagicMock(data=SimpleNamespace(lifecycle_state=state, size_in_gbs=size))
            for state, size in [("AVAILABLE", 100), ("AVAILABLE", 100), ("PROVISIONING", 100),
                                ("AVAILABLE", 150)] * 2]

        self.cloud.update_disk(self.args)

        self.assertEqual(
            [("d0", 150), ("d1", 150)],
            [(volume_id, details.size_in_gbs)
             for (volume_id, details), _ in self.blockstorage.update_volume.call_args_list])
        self.assertEqual(8, self.blockstorage.get_volume.call_count)
        self.assertEqual(4, sleep.call_count)

    def test_leaves_a_volume_that_already_has_the_new_size(self):
        self.blockstorage.get_volume.return_value.data = SimpleNamespace(
            lifecycle_state="AVAILABLE", size_in_gbs=150)

        self.cloud.update_disk(self.args)

        self.blockstorage.update_volume.assert_not_called()

    @patch("ybops.cloud.oci.utils.time.sleep")
    def test_retry_waits_for_a_resize_that_is_still_running(self, sleep):
        self.blockstorage.get_volume.side_effect = [
            MagicMock(data=SimpleNamespace(lifecycle_state=state, size_in_gbs=size))
            for state, size in [("PROVISIONING", 100), ("AVAILABLE", 150)] * 2]

        self.cloud.update_disk(self.args)

        self.blockstorage.update_volume.assert_not_called()
        self.assertEqual(2, sleep.call_count)

    @patch("ybops.cloud.oci.utils.time.sleep")
    @patch("ybops.cloud.oci.utils.time.time", side_effect=[0, 0, 0, 0, 300])
    def test_resize_that_never_finishes_times_out(self, _, sleep):
        self.blockstorage.get_volume.side_effect = [
            MagicMock(data=SimpleNamespace(lifecycle_state=state, size_in_gbs=100))
            for state in ("AVAILABLE", "PROVISIONING")]

        with self.assertRaises(YBOpsRuntimeError) as ctx:
            self.cloud.update_disk(self.args)
        self.assertIn("Timeout waiting for volume d0", str(ctx.exception))
        self.assertIn("last seen PROVISIONING at 100 GB", str(ctx.exception))
        self.blockstorage.update_volume.assert_called_once()

    @patch("ybops.cloud.oci.utils.time.sleep")
    @patch("ybops.cloud.oci.utils.time.time", side_effect=[0, 0, 0, 0, 300])
    def test_resize_that_never_applies_reports_the_size_seen(self, _, sleep):
        self.blockstorage.get_volume.return_value.data = SimpleNamespace(
            lifecycle_state="AVAILABLE", size_in_gbs=100)

        with self.assertRaises(YBOpsRuntimeError) as ctx:
            self.cloud.update_disk(self.args)
        self.assertIn("last seen AVAILABLE at 100 GB", str(ctx.exception))

    @patch("ybops.cloud.common.cloud.RemoteShell")
    def test_expand_file_system_rescans_device_before_growing(self, remote_shell_class):
        remote_shell = remote_shell_class.return_value
        remote_shell.check_exec_command.side_effect = [
            "/dev/disk/by-uuid/data-disk\n", "/dev/sdb\n", "", ""]

        self.cloud.expand_file_system(self.args, {"ssh_host": "10.0.0.1"})

        commands = [c.args[0] for c in remote_shell.check_exec_command.call_args_list]
        self.assertEqual("findmnt -rn -M /mnt/d0 -o SOURCE", commands[0])
        self.assertEqual("readlink -f -- /dev/disk/by-uuid/data-disk", commands[1])
        self.assertIn("dd iflag=direct if=/dev/sdb of=/dev/null count=1", commands[2])
        self.assertIn("echo 1 > /sys/class/block/sdb/device/rescan;", commands[2])
        # 150 GiB in 512-byte sectors.
        self.assertIn("want=314572800;", commands[2])
        self.assertIn("$(cat /sys/class/block/sdb/size)", commands[2])
        self.assertEqual("sudo xfs_growfs /mnt/d0", commands[3])

    @patch("ybops.cloud.common.cloud.RemoteShell")
    def test_expand_file_system_rejects_unexpected_device(self, remote_shell_class):
        remote_shell = remote_shell_class.return_value
        remote_shell.check_exec_command.side_effect = ["/dev/mapper/vg-lv\n", "/dev/dm-0\n"]

        with self.assertRaises(YBOpsRuntimeError):
            self.cloud.expand_file_system(self.args, {"ssh_host": "10.0.0.1"})
        self.assertEqual(2, remote_shell.check_exec_command.call_count)

    @patch("ybops.cloud.common.cloud.RemoteShell")
    def test_expand_file_system_leaves_local_nvme_shapes(self, remote_shell_class):
        # These shapes have local NVMe data disks and no block volumes to grow.
        self.args.instance_type = "VM.DenseIO.E4.Flex"

        self.cloud.expand_file_system(self.args, {"ssh_host": "10.0.0.1"})

        remote_shell_class.assert_not_called()


class TestOciReplaceRootVolumeMethod(TestCase):
    def test_replaces_boot_volume_between_stop_and_start(self):
        method = object.__new__(OciReplaceRootVolumeMethod)
        method.cloud = MagicMock()
        method.cloud.name = "oci"
        method.get_server_ports_to_check = MagicMock(return_value=[22])
        host_info = {"id": INSTANCE_ID, "name": "yb-n1", "private_ip": "10.0.0.1"}
        args = SimpleNamespace(
            search_pattern="yb-n1", replacement_disk=IMAGE_ID, boot_script=None,
            capacity_reservation=None, force_replacement=True)

        method._replace_root_volume(
            args, *method._host_info_with_current_root_volume(args, host_info))

        self.assertEqual(
            [
                call.stop_instance(host_info),
                call.replace_boot_volume(host_info, IMAGE_ID, force=True),
                call.start_instance(host_info, [22], None),
            ],
            method.cloud.mock_calls)

    def test_holds_capacity_reservation_across_boot_volume_replacement(self):
        method = object.__new__(OciReplaceRootVolumeMethod)
        method.cloud = MagicMock()
        method.cloud.name = "oci"
        method.get_server_ports_to_check = MagicMock(return_value=[22])
        host_info = {"id": INSTANCE_ID, "name": "yb-n1", "private_ip": "10.0.0.1"}
        args = SimpleNamespace(
            search_pattern="yb-n1", replacement_disk=IMAGE_ID, boot_script=None,
            capacity_reservation=RESERVATION_ID, force_replacement=True)

        method._replace_root_volume(
            args, *method._host_info_with_current_root_volume(args, host_info))

        self.assertEqual(
            [
                call.stop_instance(host_info),
                call.set_capacity_reservation(host_info, RESERVATION_ID),
                call.replace_boot_volume(host_info, IMAGE_ID, force=True),
                call.start_instance(host_info, [22], RESERVATION_ID),
            ],
            method.cloud.mock_calls)
