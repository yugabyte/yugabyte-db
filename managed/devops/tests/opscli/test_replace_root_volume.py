#!/bin/python3

from types import SimpleNamespace
from unittest import TestCase
from unittest.mock import MagicMock, call, patch

from ybops.cloud.aws.method import AwsReplaceRootVolumeMethod
from ybops.cloud.azure.method import AzureReplaceRootVolumeMethod
from ybops.cloud.gcp.method import GcpReplaceRootVolumeMethod
from ybops.common.exceptions import YBOpsRuntimeError


class TestReplaceRootVolume(TestCase):
    def _aws_method(self, cloud):
        method = object.__new__(AwsReplaceRootVolumeMethod)
        method.cloud = cloud
        return method

    def _aws_cloud(self, failing_volume):
        cloud = MagicMock()
        cloud.name = "aws"
        cloud.get_disk.return_value = None

        def mount_disk(host_info, volume, label):
            if volume == failing_volume:
                raise RuntimeError("attach failed")
        cloud.mount_disk.side_effect = mount_disk
        return cloud

    @patch.object(AwsReplaceRootVolumeMethod, "get_server_ports_to_check", return_value=[22])
    def test_aws_failed_attach_reattaches_the_original_root(self, _):
        cloud = self._aws_cloud(failing_volume="vol-new")
        host_info = {"id": "i-1"}
        args = SimpleNamespace(search_pattern="yb-n1", replacement_disk="vol-new",
                               root_device_name="/dev/sda1", boot_script=None)

        with self.assertRaisesRegex(RuntimeError, "attach failed"):
            self._aws_method(cloud)._replace_root_volume(args, host_info, "vol-old")

        cloud.unmount_disk.assert_called_once_with(host_info, "vol-old")
        self.assertEqual(cloud.mount_disk.call_args_list, [
            call(host_info, "vol-new", "/dev/sda1"),
            call(host_info, "vol-old", "/dev/sda1"),
        ])
        cloud.start_instance.assert_called_once()

    @patch.object(AwsReplaceRootVolumeMethod, "get_server_ports_to_check", return_value=[22])
    def test_aws_successful_swap_attaches_only_the_new_root(self, _):
        cloud = self._aws_cloud(failing_volume=None)
        host_info = {"id": "i-1"}
        args = SimpleNamespace(search_pattern="yb-n1", replacement_disk="vol-new",
                               root_device_name="/dev/sda1", boot_script=None)

        self._aws_method(cloud)._replace_root_volume(args, host_info, "vol-old")

        cloud.mount_disk.assert_called_once_with(host_info, "vol-new", "/dev/sda1")
        cloud.start_instance.assert_called_once()

    @patch.object(AwsReplaceRootVolumeMethod, "get_server_ports_to_check", return_value=[22])
    def test_aws_failed_attach_that_left_the_replacement_attached_detaches_it(self, _):
        # The attach call went through, but the step after it failed, as when the volume_in_use
        # waiter gives up or setting DeleteOnTermination fails.
        cloud = MagicMock()
        cloud.name = "aws"
        attached = {"vol-old": False, "vol-new": False}

        def get_disk(host_info, volume, args):
            if attached[volume]:
                return {"State": "in-use",
                        "Attachments": [{"InstanceId": "i-1", "State": "attached"}]}
            return {"State": "available", "Attachments": []}

        def mount_disk(host_info, volume, label):
            if any(attached.values()):
                raise RuntimeError("device {} already in use".format(label))
            attached[volume] = True
            if volume == "vol-new":
                raise RuntimeError("waiter failed")

        def unmount_disk(host_info, volume):
            attached[volume] = False

        attached["vol-old"] = True
        cloud.get_disk.side_effect = get_disk
        cloud.mount_disk.side_effect = mount_disk
        cloud.unmount_disk.side_effect = unmount_disk
        host_info = {"id": "i-1"}
        args = SimpleNamespace(search_pattern="yb-n1", replacement_disk="vol-new",
                               root_device_name="/dev/sda1", boot_script=None)

        with self.assertRaisesRegex(RuntimeError, "waiter failed"):
            self._aws_method(cloud)._replace_root_volume(args, host_info, "vol-old")

        self.assertEqual(cloud.unmount_disk.call_args_list, [
            call(host_info, "vol-old"),
            call(host_info, "vol-new"),
        ])
        self.assertEqual(attached, {"vol-old": True, "vol-new": False})
        cloud.start_instance.assert_called_once()

    @patch.object(AwsReplaceRootVolumeMethod, "get_server_ports_to_check", return_value=[22])
    def test_aws_failed_reattach_reports_both_errors_and_leaves_the_instance_stopped(self, _):
        cloud = MagicMock()
        cloud.name = "aws"
        cloud.get_disk.return_value = None
        cloud.mount_disk.side_effect = RuntimeError("attach failed")
        host_info = {"id": "i-1"}
        args = SimpleNamespace(search_pattern="yb-n1", replacement_disk="vol-new",
                               root_device_name="/dev/sda1", boot_script=None)

        with self.assertRaises(YBOpsRuntimeError) as raised:
            self._aws_method(cloud)._replace_root_volume(args, host_info, "vol-old")

        self.assertIn("vol-new", str(raised.exception))
        self.assertIn("vol-old", str(raised.exception))
        self.assertEqual(cloud.mount_disk.call_count, 2)
        cloud.start_instance.assert_not_called()

    @patch.object(AzureReplaceRootVolumeMethod, "get_server_ports_to_check", return_value=[22])
    def test_azure_swap_attaches_the_new_disk_without_detaching(self, _):
        cloud = MagicMock()
        cloud.name = "azu"
        method = object.__new__(AzureReplaceRootVolumeMethod)
        method.cloud = cloud
        host_info = {"id": "i-1"}
        args = SimpleNamespace(search_pattern="yb-n1", replacement_disk="disk-new",
                               boot_script=None)

        method._replace_root_volume(args, host_info, "disk-old")

        cloud.unmount_disk.assert_not_called()
        cloud.mount_disk.assert_called_once_with(host_info, "disk-new")
        cloud.start_instance.assert_called_once()

    def test_gcp_original_root_is_the_disk_named_after_the_instance(self):
        method = object.__new__(GcpReplaceRootVolumeMethod)
        args = SimpleNamespace(
            search_pattern="yb-n1",
            replacement_disk="projects/p/zones/z/disks/yb-n1-new")

        self.assertEqual(method._original_root_volume(args, "persistent-disk-0"),
                         "projects/p/zones/z/disks/yb-n1")
