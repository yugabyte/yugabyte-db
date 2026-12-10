#!/bin/python3

from types import SimpleNamespace
from unittest import TestCase
from unittest.mock import MagicMock, call, patch

from ybops.cloud.aws.method import AwsReplaceRootVolumeMethod
from ybops.cloud.gcp.method import GcpReplaceRootVolumeMethod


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

    def test_gcp_original_root_is_the_disk_named_after_the_instance(self):
        method = object.__new__(GcpReplaceRootVolumeMethod)
        args = SimpleNamespace(
            search_pattern="yb-n1",
            replacement_disk="projects/p/zones/z/disks/yb-n1-new")

        self.assertEqual(method._original_root_volume(args, "persistent-disk-0"),
                         "projects/p/zones/z/disks/yb-n1")
